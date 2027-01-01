/*
 * Xapian implementation for the Netatalk Spotlight backend.
 *
 * Copyright (c) 2026 Daniel Markstedt <daniel@mindani.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "etc/spotlight/xapian/sl_xapian.h"

#include <sys/stat.h>
#include <sys/types.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__sun)
#include <sys/acl.h>
#elif defined(__linux__)
#include <sys/xattr.h>
#ifdef HAVE_POSIX_ACLS
#include <sys/acl.h>
#include <acl/libacl.h>
#endif
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <exception>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <xapian.h>
#include <magic.h>

extern "C" bool unix_path_readable(const char *path, const struct stat *sb);

namespace
{

const Xapian::valueno VALUE_PATH = 0;
const Xapian::valueno VALUE_TYPE = 1;
const Xapian::valueno VALUE_MTIME = 2;
const Xapian::valueno VALUE_SIZE = 3;
const Xapian::valueno VALUE_MIME = 4;
const Xapian::valueno VALUE_GENERATION = 5;
const size_t TEXT_MAX_BYTES = 16 * 1024 * 1024;
const size_t TEXT_SAMPLE_BYTES = 4096;
const Xapian::doccount QUERY_PAGE_SIZE = 256;
const unsigned int QUERY_MAX_REOPEN_RETRIES = 5;

class ScopedFd
{
public:
    explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
    ~ScopedFd()
    {
        reset();
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;

    int get() const noexcept
    {
        return fd_;
    }

    int release() noexcept
    {
        int out = fd_;
        fd_ = -1;
        return out;
    }

    void reset(int fd = -1) noexcept
    {
        if (fd_ >= 0) {
            close(fd_);
        }

        fd_ = fd;
    }

private:
    int fd_;
};

class ScopedDir
{
public:
    explicit ScopedDir(DIR *dir = nullptr) noexcept : dir_(dir) {}
    ~ScopedDir()
    {
        if (dir_ != nullptr) {
            closedir(dir_);
        }
    }
    ScopedDir(const ScopedDir &) = delete;
    ScopedDir &operator=(const ScopedDir &) = delete;

    DIR *get() const noexcept
    {
        return dir_;
    }

private:
    DIR *dir_;
};
const char METADATA_SCHEMA_VERSION[] = "netatalk.schema_version";
const char METADATA_VOLUME_UUID[] = "netatalk.volume_uuid";
const char METADATA_VOLUME_PATH[] = "netatalk.volume_path";
const char METADATA_VOLUME_ROOT_DEV[] = "netatalk.volume_root_dev";
const char METADATA_VOLUME_ROOT_INO[] = "netatalk.volume_root_ino";
const char METADATA_LAST_COMPLETE_GENERATION[] =
    "netatalk.last_complete_generation";
const char METADATA_LAST_SCAN_TIME[] = "netatalk.last_scan_time";
const char METADATA_COVERAGE[] = "netatalk.coverage";
const char COVERAGE_COMPLETE[] = "complete";
const char COVERAGE_PARTIAL[] = "partial";
const char INDEX_SCHEMA_VERSION[] = "2";

const sl_xapian_fault_hooks_t *&fault_hooks_slot()
{
    static const sl_xapian_fault_hooks_t *hooks = nullptr;
    return hooks;
}

int fault_walk_errno_for_path(const std::string &path)
{
    const sl_xapian_fault_hooks_t *hooks = fault_hooks_slot();

    if (hooks == nullptr
            || hooks->walk_fail_suffix == nullptr
            || hooks->walk_fail_errno == 0) {
        return 0;
    }

    if (std::string_view suffix(hooks->walk_fail_suffix);
            !suffix.empty() && path.size() >= suffix.size()
            && path.compare(path.size() - suffix.size(), suffix.size(),
                            suffix) == 0) {
        return hooks->walk_fail_errno;
    }

    return 0;
}

/*
 * A scope that runs as the owner of the indexes. The indexes live in a
 * directory only the owner can enter, and any libxapian call may open or
 * create a file there, so every one of them runs inside such a scope. Nothing
 * that reads a file being indexed does.
 */
class IndexOwnerScope
{
public:
    IndexOwnerScope()
    {
        sl_xapian_become_index_owner();
    }

    ~IndexOwnerScope()
    {
        sl_xapian_unbecome_index_owner();
    }

    IndexOwnerScope(const IndexOwnerScope &) = delete;
    IndexOwnerScope &operator=(const IndexOwnerScope &) = delete;
};

/*
 * A writable database for code that reads files between index updates: the
 * session reads, and each call through with() writes as the index owner.
 * Opening and destruction run as the owner too, since the destructor commits
 * pending changes.
 */
class IndexWriter
{
public:
    IndexWriter(const std::string &path, int flags)
    {
        IndexOwnerScope owner;
        db.emplace(path, flags);
    }

    ~IndexWriter()
    {
        IndexOwnerScope owner;
        db.reset();
    }

    IndexWriter(const IndexWriter &) = delete;
    IndexWriter &operator=(const IndexWriter &) = delete;

    template <typename F>
    decltype(auto) with(F &&f)
    {
        IndexOwnerScope owner;
        return std::forward<F>(f)(*db);
    }

private:
    std::optional<Xapian::WritableDatabase> db;
};

class XapianTransaction
{
public:
    explicit XapianTransaction(IndexWriter &db) : db(db)
    {
        db.with([](Xapian::WritableDatabase & w) {
            w.begin_transaction();
        });
        active = true;
    }

    ~XapianTransaction()
    {
        if (active) {
            try {
                db.with([](Xapian::WritableDatabase & w) {
                    w.cancel_transaction();
                });
            } catch (...) {
                // Destructors must not throw.
            }
        }
    }

    XapianTransaction(const XapianTransaction &) = delete;
    XapianTransaction &operator=(const XapianTransaction &) = delete;

    void commit()
    {
        db.with([](Xapian::WritableDatabase & w) {
            w.commit_transaction();
        });
        active = false;
    }

private:
    IndexWriter &db;
    bool active = false;
};

class MagicCookie
{
public:
    MagicCookie() = default;
    ~MagicCookie()
    {
        if (cookie != nullptr) {
            magic_close(cookie);
        }
    }

    MagicCookie(const MagicCookie &) = delete;
    MagicCookie &operator=(const MagicCookie &) = delete;

    bool open(std::string &errmsg)
    {
        cookie = magic_open(MAGIC_MIME_TYPE);

        if (cookie == nullptr) {
            errmsg = "magic_open failed";
            return false;
        }

        if (magic_load(cookie, nullptr) != 0) {
            errmsg = magic_error(cookie) ? magic_error(cookie) : "magic_load failed";
            magic_close(cookie);
            cookie = nullptr;
            return false;
        }

        return true;
    }

    magic_t get() const
    {
        return cookie;
    }

private:
    magic_t cookie = nullptr;
};

void set_error(char *errbuf, size_t errlen, const std::string &msg)
{
    if (errbuf == nullptr || errlen == 0) {
        return;
    }

    snprintf(errbuf, errlen, "%s", msg.c_str());
}

std::string basename_of(const std::string &path)
{
    size_t slash = path.rfind('/');

    if (slash == std::string::npos) {
        return path;
    }

    return path.substr(slash + 1);
}

bool metadata_name(const char *name)
{
    return strcmp(name, ".") == 0
           || strcmp(name, "..") == 0
           || strcmp(name, ".AppleDB") == 0
           || strcmp(name, ".AppleDesktop") == 0
           || strcmp(name, ".AppleDouble") == 0
           || strcmp(name, ".Parent") == 0
           || strncmp(name, "._", 2) == 0;
}

bool path_in_scope(const std::string &path, const std::string &scope)
{
    if (scope.empty() || scope == "/") {
        return true;
    }

    if (path == scope) {
        return true;
    }

    return path.size() > scope.size()
           && path.compare(0, scope.size(), scope) == 0
           && path[scope.size()] == '/';
}

std::string fnv1a_hex(const std::string &s)
{
    uint64_t hash = 1469598103934665603ULL;
    char buf[32];

    for (char c : s) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ULL;
    }

    snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
    return std::string(buf);
}

std::string unique_term_for_path(const std::string &path)
{
    return std::string("Q") + fnv1a_hex(path);
}

std::string number_value(uint64_t n)
{
    std::ostringstream os;
    os << n;
    return os.str();
}

bool parse_uint64_value(const std::string &s, uint64_t &out)
{
    if (s.empty()) {
        return false;
    }

    char *end = nullptr;
    errno = 0;
    unsigned long long value = strtoull(s.c_str(), &end, 10);

    if (errno != 0 || end == s.c_str() || *end != '\0') {
        return false;
    }

    out = static_cast<uint64_t>(value);
    return true;
}

std::string next_generation_id(const Xapian::Database &db)
{
    uint64_t last = 0;
    parse_uint64_value(db.get_metadata(METADATA_LAST_COMPLETE_GENERATION), last);
    return number_value(last + 1);
}

/*
 * Classify a database directory that could not be opened as a ready Xapian DB:
 *  - returns 1 when the directory is missing or has no iam* header file yet
 *    (uninitialized, or a concurrent creator has only created flintlock so far)
 *  - returns 0 when an iam* header exists and is readable (e.g. corrupt DB)
 *  - returns -1 when the directory or an iam* file cannot be read (EACCES/EIO)
 */
int classify_unopened_db_dir(const char *db_path)
{
    struct stat st;

    if (lstat(db_path, &st) != 0) {
        return errno == ENOENT ? 1 : -1;
    }

    if (!S_ISDIR(st.st_mode)) {
        return -1;
    }

    DIR *dir = opendir(db_path);

    if (dir == nullptr) {
        return -1;
    }

    int dfd = dirfd(dir);

    if (dfd < 0) {
        closedir(dir);
        return -1;
    }

    bool has_iam = false;
    bool unreadable_iam = false;
    const struct dirent *de;

    while ((de = readdir(dir)) != nullptr) {
        if (strncmp(de->d_name, "iam", 3) != 0) {
            continue;
        }

        int fd = openat(dfd, de->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

        if (fd < 0) {
            if (errno != ENOENT) {
                unreadable_iam = true;
            }
        } else {
            if (struct stat fst; fstat(fd, &fst) == 0 && fst.st_size > 0) {
                has_iam = true;
            }

            close(fd);
        }
    }

    closedir(dir);

    if (unreadable_iam) {
        return -1;
    }

    return has_iam ? 0 : 1;
}

void set_scan_metadata(Xapian::WritableDatabase &db,
                       const std::string &volume_path,
                       const std::string &volume_uuid,
                       dev_t root_dev,
                       ino_t root_ino,
                       const std::string &generation,
                       bool partial)
{
    db.set_metadata(METADATA_SCHEMA_VERSION, INDEX_SCHEMA_VERSION);
    db.set_metadata(METADATA_VOLUME_UUID, volume_uuid);
    db.set_metadata(METADATA_VOLUME_PATH, volume_path);
    db.set_metadata(METADATA_VOLUME_ROOT_DEV,
                    number_value(static_cast<uint64_t>(root_dev)));
    db.set_metadata(METADATA_VOLUME_ROOT_INO,
                    number_value(static_cast<uint64_t>(root_ino)));
    db.set_metadata(METADATA_LAST_COMPLETE_GENERATION, generation);
    db.set_metadata(METADATA_LAST_SCAN_TIME,
                    number_value(static_cast<uint64_t>(time(nullptr))));
    db.set_metadata(METADATA_COVERAGE,
                    partial ? COVERAGE_PARTIAL : COVERAGE_COMPLETE);
}

std::string lower_string(const std::string &s)
{
    std::string out = s;

    for (char &c : out) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }

    return out;
}

std::string trim_mime(const std::string &mime)
{
    size_t start = 0;
    size_t end = mime.find(';');
    std::string s = lower_string(mime.substr(0, end));

    while (start < s.size() && isspace(static_cast<unsigned char>(s[start]))) {
        start++;
    }

    end = s.size();

    while (end > start && isspace(static_cast<unsigned char>(s[end - 1]))) {
        end--;
    }

    return s.substr(start, end - start);
}

template <size_t N>
bool has_suffix(const std::string &s, const char (&suffix)[N])
{
    return s.size() >= N - 1
           && s.compare(s.size() - (N - 1), N - 1, suffix) == 0;
}

template <size_t N>
bool starts_with(const std::string &s, const char (&prefix)[N])
{
    return s.compare(0, N - 1, prefix) == 0;
}

std::string exact_term(const char *prefix, const std::string &value)
{
    return std::string(prefix) + lower_string(value);
}

void add_exact_term(Xapian::Document &doc,
                    const char *prefix,
                    const std::string &value)
{
    if (!value.empty()) {
        doc.add_term(exact_term(prefix, value));
    }
}

void add_category_term(Xapian::Document &doc, const char *category)
{
    add_exact_term(doc, "XK", category);
}

bool source_mime_or_name(const std::string &mime,
                         const std::string &lower_path)
{
    static const char *source_mimes[] = {
        "application/ecmascript",
        "application/javascript",
        "application/json",
        "application/x-csh",
        "application/x-perl",
        "application/x-php",
        "application/x-python",
        "application/x-ruby",
        "application/x-shellscript",
        "application/x-sh",
        "application/x-tcl",
        "text/css",
        "text/ecmascript",
        "text/javascript",
        "text/x-asm",
        "text/x-c",
        "text/x-c++",
        "text/x-cmake",
        "text/x-diff",
        "text/x-java",
        "text/x-makefile",
        "text/x-objcsrc",
        "text/x-patch",
        "text/x-python",
        "text/x-script",
        "text/x-shellscript",
        nullptr
    };

    for (size_t i = 0; source_mimes[i] != nullptr; i++) {
        if (mime == source_mimes[i]) {
            return true;
        }
    }

    return has_suffix(lower_path, ".c")
           || has_suffix(lower_path, ".cc")
           || has_suffix(lower_path, ".cpp")
           || has_suffix(lower_path, ".cxx")
           || has_suffix(lower_path, ".h")
           || has_suffix(lower_path, ".hh")
           || has_suffix(lower_path, ".hpp")
           || has_suffix(lower_path, ".java")
           || has_suffix(lower_path, ".js")
           || has_suffix(lower_path, ".json")
           || has_suffix(lower_path, ".m")
           || has_suffix(lower_path, ".mm")
           || has_suffix(lower_path, ".php")
           || has_suffix(lower_path, ".pl")
           || has_suffix(lower_path, ".py")
           || has_suffix(lower_path, ".rb")
           || has_suffix(lower_path, ".sh")
           || has_suffix(lower_path, ".swift");
}

bool presentation_mime(const std::string &mime)
{
    return mime == "application/vnd.ms-powerpoint"
           || mime == "application/vnd.oasis.opendocument.presentation"
           || mime ==
    "application/vnd.openxmlformats-officedocument.presentationml.presentation"
           || mime == "application/x-iwork-keynote-sffkey";
}

bool font_mime(const std::string &mime)
{
    return starts_with(mime, "font/")
           || starts_with(mime, "application/font")
           || starts_with(mime, "application/x-font")
           || mime == "application/vnd.ms-fontobject";
}

bool executable_mime(const std::string &mime)
{
    return mime == "application/x-executable"
           || mime == "application/x-mach-binary"
           || mime == "application/x-pie-executable"
           || mime == "application/x-sharedlib"
           || mime == "application/x-dosexec"
           || mime == "application/vnd.microsoft.portable-executable";
}

bool document_mime(const std::string &mime)
{
    return starts_with(mime, "text/")
           || mime == "application/msword"
           || mime == "application/pdf"
           || mime == "application/rtf"
           || mime == "application/vnd.oasis.opendocument.text"
           || mime ==
    "application/vnd.openxmlformats-officedocument.wordprocessingml.document"
           || mime == "application/xhtml+xml"
           || mime == "application/xml"
           || presentation_mime(mime);
}

/*
 * Return true if the open file or directory descriptor carries an extended
 * (non-trivial) ACL beyond classic POSIX permission bits. Fails closed (returns
 * true) on unexpected errors so body text is not exposed when ACL status cannot
 * be determined.
 */
bool fd_has_extended_acl(int fd)
{
    if (fd < 0) {
        return true;
    }

#if defined(__APPLE__)
    errno = 0;
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);

    if (acl == nullptr) {
        if (errno == ENOENT || errno == ENOTSUP || errno == EOPNOTSUPP
                || errno == EINVAL) {
            return false;
        }

        return true;
    }

    acl_entry_t entry = nullptr;
    bool has = (acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0);
    acl_free(acl);
    return has;
#elif defined(__linux__)
#ifdef HAVE_POSIX_ACLS
    errno = 0;
    int ext = acl_extended_fd(fd);

    if (ext > 0) {
        return true;
    }

    if (ext < 0 && errno != ENOTSUP && errno != EOPNOTSUPP
            && errno != ENOSYS && errno != ENODATA) {
        return true;
    }

#else
    /* A minimal 3-entry POSIX ACL xattr is 4 + 3*8 = 28 bytes. */
    errno = 0;
    ssize_t psz = fgetxattr(fd, "system.posix_acl_access", nullptr, 0);

    if (psz > 28) {
        return true;
    }

    if (psz < 0 && errno != ENODATA && errno != ENOTSUP
            && errno != EOPNOTSUPP && errno != ENOSYS) {
        return true;
    }

#endif
    errno = 0;

    if (ssize_t nsz = fgetxattr(fd, "system.nfs4_acl", nullptr, 0); nsz >= 0) {
        return true;
    }

    if (errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP
            && errno != ENOSYS) {
        return true;
    }

    return false;
#elif defined(__FreeBSD__)
    const acl_type_t types[] = { ACL_TYPE_NFS4, ACL_TYPE_ACCESS };

    for (acl_type_t t : types) {
        errno = 0;
        acl_t acl = acl_get_fd_np(fd, t);

        if (acl == nullptr) {
            if (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP
                    || errno == ENOENT) {
                continue;
            }

            return true;
        }

        int trivial = 0;
        int rc = acl_is_trivial_np(acl, &trivial);
        acl_free(acl);

        if (rc != 0 || trivial == 0) {
            return true;
        }
    }

    return false;
#elif defined(__sun)
    acl_t *aclp = nullptr;
    errno = 0;

    if (facl_get(fd, ACL_NO_TRIVIAL, &aclp) != 0) {
        if (errno == ENOSYS || errno == ENOTSUP || errno == EINVAL) {
            return false;
        }

        return true;
    }

    if (aclp != nullptr) {
        acl_free(aclp);
        return true;
    }

    return false;
#else
    return false;
#endif
}

bool dir_fd_is_public(int dirfd, const struct stat &st)
{
    return (st.st_mode & S_IXOTH) != 0 && !fd_has_extended_acl(dirfd);
}

int open_dir_nofollow(int parent_fd, const char *name, struct stat &st)
{
    int fd = openat(parent_fd, name,
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        int saved_errno = errno != 0 ? errno : ENOTDIR;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    return fd;
}

int open_reg_nofollow(int parent_fd,
                      const char *name,
                      const struct stat &expected_st,
                      struct stat &fst)
{
    int fd = openat(parent_fd, name,
                    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, &fst) != 0
            || !S_ISREG(fst.st_mode)
            || fst.st_dev != expected_st.st_dev
            || fst.st_ino != expected_st.st_ino) {
        close(fd);
        errno = ELOOP;
        return -1;
    }

    return fd;
}

bool verify_write_identity(const Xapian::Database &db,
                           const std::string &volume_path,
                           const std::string &volume_uuid,
                           std::string &errmsg)
{
    if (db.get_metadata(METADATA_SCHEMA_VERSION).empty()) {
        return true;
    }

    std::string stored_path = db.get_metadata(METADATA_VOLUME_PATH);
    std::string stored_uuid = db.get_metadata(METADATA_VOLUME_UUID);

    if (stored_path != volume_path) {
        errmsg = "Xapian index identity mismatch: database belongs to '"
                 + stored_path + "', not '" + volume_path + "'";
        return false;
    }

    if (!volume_uuid.empty() && !stored_uuid.empty()
            && stored_uuid != volume_uuid) {
        errmsg = "Xapian index identity mismatch: database UUID '"
                 + stored_uuid + "' does not match '" + volume_uuid + "'";
        return false;
    }

    return true;
}

bool verify_volume_root_unchanged(const Xapian::Database &db,
                                  const std::string &volume_path,
                                  const struct stat &root_st,
                                  std::string &errmsg)
{
    uint64_t prev_dev = 0;

    if (!parse_uint64_value(db.get_metadata(METADATA_VOLUME_ROOT_DEV),
                            prev_dev)) {
        return true;
    }

    uint64_t prev_ino = 0;

    if (!parse_uint64_value(db.get_metadata(METADATA_VOLUME_ROOT_INO),
                            prev_ino)) {
        return true;
    }

    if (prev_dev != static_cast<uint64_t>(root_st.st_dev)
            || prev_ino != static_cast<uint64_t>(root_st.st_ino)) {
        errmsg = volume_path + ": volume root dev/ino changed; "
                               "refusing to overwrite index";
        return false;
    }

    return true;
}

std::string strip_trailing_slashes(const std::string &s)
{
    size_t end = s.size();

    while (end > 1 && s[end - 1] == '/') {
        end--;
    }

    return s.substr(0, end);
}

/*
 * Walk from volume_path down to the parent directory of path using openat()
 * with O_NOFOLLOW so no symlink can redirect indexing, and compute whether
 * every ancestor directory up to and including volume_path is world-searchable
 * and free of extended ACLs.
 *
 * When path equals volume_path, sets parent_fd = -1 and is_root = true.
 */
bool open_parent_relative_to_volume(const std::string &volume_path,
                                    const std::string &path,
                                    int &parent_fd,
                                    std::string &base_name,
                                    bool &ancestors_public,
                                    bool &is_root,
                                    dev_t &volume_dev,
                                    std::string &errmsg)
{
    parent_fd = -1;
    base_name.clear();
    ancestors_public = false;
    is_root = false;
    std::string norm_vol = strip_trailing_slashes(volume_path);
    std::string norm_path = strip_trailing_slashes(path);

    if (!path_in_scope(norm_path, norm_vol)) {
        errmsg = path + " is outside volume " + volume_path;
        return false;
    }

    struct stat root_st;

    int cur_fd = open_dir_nofollow(AT_FDCWD, norm_vol.c_str(), root_st);

    if (cur_fd < 0) {
        errmsg = norm_vol + ": " + strerror(errno);
        return false;
    }

    volume_dev = root_st.st_dev;
    bool pub = dir_fd_is_public(cur_fd, root_st);

    if (norm_path == norm_vol) {
        close(cur_fd);
        ancestors_public = pub;
        is_root = true;
        return true;
    }

    size_t pos = norm_vol == "/" ? 1 : norm_vol.size() + 1;
    std::vector<std::string> parts;

    while (pos < norm_path.size()) {
        size_t slash = norm_path.find('/', pos);
        std::string comp = (slash == std::string::npos)
                           ? norm_path.substr(pos)
                           : norm_path.substr(pos, slash - pos);

        if (comp.empty() || comp == "." || comp == "..") {
            close(cur_fd);
            errmsg = path + ": invalid path component";
            return false;
        }

        parts.push_back(comp);

        if (slash == std::string::npos) {
            break;
        }

        pos = slash + 1;
    }

    if (parts.empty()) {
        close(cur_fd);
        ancestors_public = pub;
        is_root = true;
        return true;
    }

    for (size_t i = 0; i + 1 < parts.size(); i++) {
        struct stat dir_st;
        int next_fd = open_dir_nofollow(cur_fd, parts[i].c_str(), dir_st);
        int saved_errno = errno;
        close(cur_fd);

        if (next_fd < 0) {
            errno = saved_errno;
            errmsg = path + ": " + strerror(saved_errno);
            return false;
        }

        if (dir_st.st_dev != volume_dev) {
            close(next_fd);
            errno = EXDEV;
            errmsg = path + ": crosses filesystem boundary";
            return false;
        }

        pub = pub && dir_fd_is_public(next_fd, dir_st);
        cur_fd = next_fd;
    }

    parent_fd = cur_fd;
    base_name = parts.back();
    ancestors_public = pub;
    return true;
}

std::string detect_mime_fd(magic_t magic,
                           int file_fd,
                           const struct stat &st)
{
    if (S_ISDIR(st.st_mode)) {
        return "inode/directory";
    }

    if (!S_ISREG(st.st_mode) || file_fd < 0) {
        return "";
    }

    if (lseek(file_fd, 0, SEEK_SET) == static_cast<off_t>(-1)) {
        return "application/octet-stream";
    }

    const char *mime = magic != nullptr
                       ? magic_descriptor(magic, file_fd) : nullptr;

    if (mime == nullptr || mime[0] == '\0') {
        return "application/octet-stream";
    }

    return trim_mime(mime);
}

void index_document_mime(Xapian::Document &doc,
                         const std::string &path,
                         const struct stat &st,
                         int file_fd,
                         magic_t magic)
{
    std::string mime = detect_mime_fd(magic, file_fd, st);
    std::string lower_path = lower_string(path);

    if (!mime.empty()) {
        doc.add_value(VALUE_MIME, mime);
        add_exact_term(doc, "XM", mime);
    }

    if (S_ISDIR(st.st_mode)) {
        add_category_term(doc, "folder");

        if (has_suffix(lower_path, ".app")) {
            add_category_term(doc, "software");
        }

        return;
    }

    if (starts_with(mime, "image/")) {
        add_category_term(doc, "image");
    }

    if (starts_with(mime, "audio/")) {
        add_category_term(doc, "audio");
    }

    if (starts_with(mime, "video/")) {
        add_category_term(doc, "video");
    }

    if (starts_with(mime, "text/")) {
        add_category_term(doc, "text");
    }

    if (mime == "application/pdf") {
        add_category_term(doc, "pdf");
    }

    if (source_mime_or_name(mime, lower_path)) {
        add_category_term(doc, "source");
        add_category_term(doc, "text");
    }

    if (executable_mime(mime) || (S_ISREG(st.st_mode) && (st.st_mode & 0111))) {
        add_category_term(doc, "executable");
        add_category_term(doc, "software");
    }

    if (font_mime(mime)) {
        add_category_term(doc, "font");
    }

    if (presentation_mime(mime)) {
        add_category_term(doc, "presentation");
    }

    if (document_mime(mime) || source_mime_or_name(mime, lower_path)) {
        add_category_term(doc, "document");
    }
}

bool read_text_fd(int file_fd,
                  const struct stat &st,
                  bool ancestors_public,
                  std::string &text)
{
    if (!ancestors_public
            || file_fd < 0
            || !S_ISREG(st.st_mode)
            || st.st_size <= 0
            || static_cast<uint64_t>(st.st_size) > TEXT_MAX_BYTES
            || (st.st_mode & S_IROTH) == 0
            || fd_has_extended_acl(file_fd)) {
        return false;
    }

    std::vector<char> buf(static_cast<size_t>(st.st_size));
    size_t off = 0;

    while (off < buf.size()) {
        ssize_t n = pread(file_fd, &buf[off], buf.size() - off,
                          static_cast<off_t>(off));

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }

            return false;
        }

        if (n == 0) {
            break;
        }

        off += static_cast<size_t>(n);
    }

    if (memchr(buf.data(), '\0', std::min(off, TEXT_SAMPLE_BYTES)) != nullptr) {
        return false;
    }

    if (memchr(buf.data(), '\0', off) != nullptr) {
        return false;
    }

    text.assign(buf.data(), off);
    return true;
}

void index_document_text(const Xapian::Document &doc,
                         const std::string &path,
                         const struct stat &st,
                         int file_fd,
                         bool ancestors_public)
{
    std::string name = basename_of(path);
    Xapian::TermGenerator tg;
    tg.set_document(doc);
    tg.index_text(name, 10, "S");

    if (S_ISREG(st.st_mode)) {
        std::string text;

        if (read_text_fd(file_fd, st, ancestors_public, text)) {
            tg.increase_termpos();
            tg.index_text(text, 1, "B");
        }
    }
}

// Builds a path's document in memory, reading the file as the session. The
// document has no database behind it, so nothing here touches the index.
Xapian::Document build_document(const std::string &path,
                                const struct stat &st,
                                int file_fd,
                                bool ancestors_public,
                                magic_t magic,
                                const std::string *generation)
{
    Xapian::Document doc;
    doc.add_term(unique_term_for_path(path));
    doc.set_data(path);
    doc.add_value(VALUE_PATH, path);
    doc.add_value(VALUE_TYPE, S_ISDIR(st.st_mode) ? "d" : "f");
    doc.add_value(VALUE_MTIME, number_value(static_cast<uint64_t>(st.st_mtime)));
    doc.add_value(VALUE_SIZE, number_value(static_cast<uint64_t>(st.st_size)));

    if (generation != nullptr) {
        doc.add_value(VALUE_GENERATION, *generation);
    }

    index_document_mime(doc, path, st, file_fd, magic);
    index_document_text(doc, path, st, file_fd, ancestors_public);
    return doc;
}

void upsert_document(IndexWriter &db,
                     const std::string &path,
                     const struct stat &st,
                     int file_fd,
                     bool ancestors_public,
                     magic_t magic,
                     const std::string *generation = nullptr)
{
    std::string unique = unique_term_for_path(path);

    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
        db.with([&unique](Xapian::WritableDatabase & w) {
            w.delete_document(unique);
        });
        return;
    }

    Xapian::Document doc = build_document(path, st, file_fd, ancestors_public,
                                          magic, generation);
    db.with([&unique, &doc](Xapian::WritableDatabase & w) {
        w.replace_document(unique, doc);
    });
}

void preserve_existing_documents(IndexWriter &db,
                                 const std::string &scope,
                                 const std::string &generation)
{
    db.with([&scope, &generation](Xapian::WritableDatabase & w) {
        Xapian::docid last = w.get_lastdocid();

        for (Xapian::docid id = 1; id <= last; id++) {
            try {
                Xapian::Document doc = w.get_document(id);

                if (std::string path = doc.get_value(VALUE_PATH);
                        !path.empty() && path_in_scope(path, scope)) {
                    doc.add_value(VALUE_GENERATION, generation);
                    w.replace_document(id, doc);
                }
            } catch (const Xapian::DocNotFoundError &) {
                // gaps are normal in Xapian docid sequences; skip silently
            }
        }
    });
}

/*
 * Walk an already-opened directory descriptor (taking ownership of dir_fd via
 * fdopendir). Every child is inspected with fstatat(..., AT_SYMLINK_NOFOLLOW)
 * and opened with openat(..., O_NOFOLLOW) so a directory swapped for a symlink
 * mid-walk cannot redirect traversal or extraction.
 *
 * Unreadable subtrees or I/O errors preserve existing documents under the
 * affected path and set partial = true so callers report degraded coverage and
 * retain a recovery request.
 */
bool walk_volume_dir(IndexWriter &db,
                     int dir_fd,
                     const std::string &path,
                     const struct stat &dir_st,
                     dev_t volume_dev,
                     bool ancestors_public,
                     magic_t magic,
                     const std::string &generation,
                     bool &partial,
                     std::string &errmsg);

bool walk_volume_subdir(IndexWriter &db,
                        int parent_dfd,
                        const char *name,
                        const std::string &child,
                        const struct stat &st,
                        dev_t volume_dev,
                        bool this_public,
                        magic_t magic,
                        const std::string &generation,
                        bool &partial,
                        std::string &errmsg)
{
    struct stat child_st;
    int child_fd = open_dir_nofollow(parent_dfd, name, child_st);

    if (child_fd < 0) {
        if (errno != ENOENT) {
            preserve_existing_documents(db, child, generation);
            partial = true;
        }

        return true;
    }

    if (child_st.st_dev != st.st_dev || child_st.st_ino != st.st_ino) {
        close(child_fd);
        preserve_existing_documents(db, child, generation);
        partial = true;
        return true;
    }

    return walk_volume_dir(db, child_fd, child, child_st, volume_dev,
                           this_public, magic, generation, partial, errmsg);
}

bool walk_volume_dir(IndexWriter &db,
                     int dir_fd,
                     const std::string &path,
                     const struct stat &dir_st,
                     dev_t volume_dev,
                     bool ancestors_public,
                     magic_t magic,
                     const std::string &generation,
                     bool &partial,
                     std::string &errmsg)
{
    ScopedFd owned_fd(dir_fd);

    if (dir_st.st_dev != volume_dev) {
        return true;
    }

    if (int injected = fault_walk_errno_for_path(path); injected != 0) {
        preserve_existing_documents(db, path, generation);
        partial = true;
        return true;
    }

    upsert_document(db, path, dir_st, -1, ancestors_public, magic, &generation);
    bool this_public = ancestors_public && dir_fd_is_public(owned_fd.get(), dir_st);
    DIR *raw_dir = fdopendir(owned_fd.get());

    if (raw_dir == nullptr) {
        preserve_existing_documents(db, path, generation);
        partial = true;
        return true;
    }

    (void)owned_fd.release();
    ScopedDir dir(raw_dir);
    int dfd = dirfd(dir.get());
    const struct dirent *de;

    for (;;) {
        errno = 0;
        de = readdir(dir.get());

        if (de == nullptr) {
            break;
        }

        if (metadata_name(de->d_name)) {
            continue;
        }

        std::string child = path;

        if (!child.empty() && child[child.size() - 1] != '/') {
            child += '/';
        }

        child += de->d_name;

        if (int injected = fault_walk_errno_for_path(child); injected != 0) {
            preserve_existing_documents(db, child, generation);
            partial = true;
            continue;
        }

        struct stat st;

        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) {
                preserve_existing_documents(db, child, generation);
                partial = true;
            }

            continue;
        }

        if (st.st_dev != volume_dev) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            if (!walk_volume_subdir(db, dfd, de->d_name, child, st, volume_dev,
                                    this_public, magic, generation, partial,
                                    errmsg)) {
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            struct stat fst;
            ScopedFd file_fd(open_reg_nofollow(dfd, de->d_name, st, fst));

            if (file_fd.get() < 0 && (errno == EIO)) {
                preserve_existing_documents(db, child, generation);
                partial = true;
                continue;
            }

            const struct stat &use_st = file_fd.get() >= 0 ? fst : st;
            upsert_document(db, child, use_st, file_fd.get(), this_public, magic,
                            &generation);
        } else {
            /* Symlinks and special files are not indexed */
            upsert_document(db, child, st, -1, false, magic, &generation);
        }
    }

    if (errno != 0) {
        preserve_existing_documents(db, path, generation);
        partial = true;
    }

    return true;
}

bool walk_subtree_dir(IndexWriter &db,
                      int dir_fd,
                      const std::string &path,
                      const struct stat &dir_st,
                      dev_t volume_dev,
                      bool ancestors_public,
                      magic_t magic,
                      const std::string *generation,
                      std::string &errmsg)
{
    ScopedFd owned_fd(dir_fd);

    if (dir_st.st_dev != volume_dev) {
        return true;
    }

    if (int injected = fault_walk_errno_for_path(path); injected != 0) {
        errmsg = path + ": " + strerror(injected);
        return false;
    }

    upsert_document(db, path, dir_st, -1, ancestors_public, magic, generation);
    bool this_public = ancestors_public && dir_fd_is_public(owned_fd.get(), dir_st);
    DIR *raw_dir = fdopendir(owned_fd.get());

    if (raw_dir == nullptr) {
        errmsg = path + ": " + strerror(errno);
        return false;
    }

    (void)owned_fd.release();
    ScopedDir dir(raw_dir);
    int dfd = dirfd(dir.get());
    const struct dirent *de;

    for (;;) {
        errno = 0;
        de = readdir(dir.get());

        if (de == nullptr) {
            break;
        }

        if (metadata_name(de->d_name)) {
            continue;
        }

        std::string child = path;

        if (!child.empty() && child[child.size() - 1] != '/') {
            child += '/';
        }

        child += de->d_name;

        if (int injected = fault_walk_errno_for_path(child); injected != 0) {
            errmsg = child + ": " + strerror(injected);
            return false;
        }

        struct stat st;

        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            errmsg = child + ": " + strerror(errno);
            return false;
        }

        if (st.st_dev != volume_dev) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            struct stat child_st;
            ScopedFd child_fd(open_dir_nofollow(dfd, de->d_name, child_st));

            if (child_fd.get() < 0) {
                errmsg = child + ": " + strerror(errno);
                return false;
            }

            if (child_st.st_dev != st.st_dev || child_st.st_ino != st.st_ino) {
                errmsg = child + ": directory changed during walk";
                return false;
            }

            if (!walk_subtree_dir(db, child_fd.release(), child, child_st,
                                  volume_dev, this_public, magic, generation,
                                  errmsg)) {
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            struct stat fst;
            ScopedFd file_fd(open_reg_nofollow(dfd, de->d_name, st, fst));
            const struct stat &use_st = file_fd.get() >= 0 ? fst : st;
            upsert_document(db, child, use_st, file_fd.get(), this_public, magic,
                            generation);
        } else {
            upsert_document(db, child, st, -1, false, magic, generation);
        }
    }

    if (errno != 0) {
        errmsg = path + ": " + strerror(errno);
        return false;
    }

    return true;
}

void delete_stale_documents(Xapian::WritableDatabase &db,
                            const std::string &volume_path,
                            const std::string &generation)
{
    Xapian::docid last = db.get_lastdocid();

    for (Xapian::docid id = 1; id <= last; id++) {
        try {
            Xapian::Document doc = db.get_document(id);

            if (std::string path = doc.get_value(VALUE_PATH);
                    !path.empty()
                    && path_in_scope(path, volume_path)
                    && doc.get_value(VALUE_GENERATION) != generation) {
                db.delete_document(id);
            }
        } catch (const Xapian::DocNotFoundError &) {
            // gaps are normal in Xapian docid sequences; skip silently
        }
    }
}

void delete_prefix_documents(Xapian::WritableDatabase &db,
                             const std::string &prefix)
{
    if (prefix.empty()) {
        return;
    }

    Xapian::docid last = db.get_lastdocid();

    for (Xapian::docid id = 1; id <= last; id++) {
        try {
            if (std::string docpath = db.get_document(id).get_value(VALUE_PATH);
                    docpath == prefix
                    || (docpath.size() > prefix.size()
                        && docpath.compare(0, prefix.size(), prefix) == 0
                        && docpath[prefix.size()] == '/')) {
                db.delete_document(id);
            }
        } catch (const Xapian::DocNotFoundError &) {
            // gaps are normal in Xapian docid sequences; skip silently
        }
    }
}

std::string strip_wildcards(const std::string &s)
{
    size_t start = 0;
    size_t end = s.size();

    while (start < end && s[start] == '*') {
        start++;
    }

    while (end > start && s[end - 1] == '*') {
        end--;
    }

    return s.substr(start, end - start);
}

void collect_values_after_key(const std::string &q,
                              const char *key,
                              std::vector<std::string> &values)
{
    size_t pos = 0;
    std::string needle(key);

    while ((pos = q.find(needle, pos)) != std::string::npos) {
        if (size_t after_key = pos + needle.size();
                after_key < q.size()
                && (isalnum(static_cast<unsigned char>(q[after_key]))
                    || q[after_key] == '_')) {
            pos = after_key;
            continue;
        }

        size_t quote1 = q.find('"', pos + needle.size());

        if (quote1 == std::string::npos) {
            break;
        }

        size_t quote2 = q.find('"', quote1 + 1);

        if (quote2 == std::string::npos) {
            break;
        }

        if (std::string value = strip_wildcards(q.substr(quote1 + 1,
                                                         quote2 - quote1 - 1)); !value.empty()) {
            values.push_back(value);
        }

        pos = quote2 + 1;
    }
}

std::vector<std::string> collect_any_values(const std::string &q)
{
    std::vector<std::string> values;
    size_t pos = 0;

    while ((pos = q.find("*==", pos)) != std::string::npos) {
        size_t quote1 = q.find('"', pos + 3);

        if (quote1 == std::string::npos) {
            break;
        }

        size_t quote2 = q.find('"', quote1 + 1);

        if (quote2 == std::string::npos) {
            break;
        }

        if (std::string value = strip_wildcards(q.substr(quote1 + 1,
                                                         quote2 - quote1 - 1)); !value.empty()) {
            values.push_back(value);
        }

        pos = quote2 + 1;
    }

    return values;
}

Xapian::Query parse_prefixed(const Xapian::Database &db,
                             const std::string &term,
                             const std::string &prefix)
{
    Xapian::QueryParser qp;
    qp.set_database(db);
    qp.set_default_op(Xapian::Query::OP_AND);
    unsigned flags = Xapian::QueryParser::FLAG_WILDCARD
                     | Xapian::QueryParser::FLAG_PARTIAL;
    return qp.parse_query(term, flags, prefix);
}

void append_mime_term(std::vector<std::string> &terms, const char *mime)
{
    terms.push_back(exact_term("XM", mime));
}

void append_category_term(std::vector<std::string> &terms,
                          const char *category)
{
    terms.push_back(exact_term("XK", category));
}

void append_type_terms_for_value(const std::string &raw_value,
                                 std::vector<std::string> &terms)
{
    std::string value = lower_string(raw_value);

    if (value.find('/') != std::string::npos) {
        append_mime_term(terms, value.c_str());
        return;
    }

    if (value == "9" || value == "public.folder") {
        append_category_term(terms, "folder");
    } else if (value == "13" || value == "public.image") {
        append_category_term(terms, "image");
    } else if (value == "10" || value == "public.audio") {
        append_category_term(terms, "audio");
    } else if (value == "7" || value == "public.movie" || value == "public.video") {
        append_category_term(terms, "video");
    } else if (value == "8") {
        append_category_term(terms, "executable");
    } else if (value == "12") {
        append_category_term(terms, "presentation");
    } else if (value == "4") {
        append_category_term(terms, "font");
    } else if (value == "public.content") {
        append_category_term(terms, "document");
    } else if (value == "public.text") {
        append_category_term(terms, "text");
    } else if (value == "public.source-code") {
        append_category_term(terms, "source");
    } else if (value == "com.apple.application") {
        append_category_term(terms, "software");
    } else if (value == "11" || value == "com.adobe.pdf") {
        append_mime_term(terms, "application/pdf");
    } else if (value == "public.jpeg") {
        append_mime_term(terms, "image/jpeg");
    } else if (value == "public.tiff") {
        append_mime_term(terms, "image/tiff");
    } else if (value == "com.compuserve.gif") {
        append_mime_term(terms, "image/gif");
    } else if (value == "public.png") {
        append_mime_term(terms, "image/png");
    } else if (value == "com.microsoft.bmp") {
        append_mime_term(terms, "image/bmp");
        append_mime_term(terms, "image/x-ms-bmp");
    } else if (value == "public.mp3") {
        append_mime_term(terms, "audio/mpeg");
    } else if (value == "public.mpeg-4-audio") {
        append_mime_term(terms, "audio/aac");
        append_mime_term(terms, "audio/mp4");
        append_mime_term(terms, "audio/x-aac");
    } else if (value == "public.plain-text") {
        append_mime_term(terms, "text/plain");
    } else if (value == "public.rtf") {
        append_mime_term(terms, "application/rtf");
        append_mime_term(terms, "text/rtf");
    } else if (value == "public.html") {
        append_mime_term(terms, "application/xhtml+xml");
        append_mime_term(terms, "text/html");
    } else if (value == "public.xml") {
        append_mime_term(terms, "application/xml");
        append_mime_term(terms, "text/xml");
    }
}

Xapian::Query no_match_query()
{
    return Xapian::Query("XNOMATCH__");
}

Xapian::Query type_query_for_value(const std::string &value)
{
    std::vector<std::string> terms;
    append_type_terms_for_value(value, terms);

    if (terms.empty()) {
        return no_match_query();
    }

    if (terms.size() == 1) {
        return Xapian::Query(terms[0]);
    }

    std::vector<Xapian::Query> queries;

    for (const auto &term : terms) {
        queries.push_back(Xapian::Query(term));
    }

    return Xapian::Query(Xapian::Query::OP_OR,
                         queries.begin(), queries.end());
}

// The values of a Spotlight query string, by the attribute they search
struct QueryTerms {
    std::vector<std::string> name;
    std::vector<std::string> text;
    std::vector<std::string> type;
    std::vector<std::string> any;

    bool empty() const
    {
        return name.empty() && text.empty() && type.empty() && any.empty();
    }
};

// Splits the client's query string as the session, without the index
QueryTerms collect_query_terms(const char *qstring)
{
    std::string q = qstring ? qstring : "";
    QueryTerms terms;
    collect_values_after_key(q, "kMDItemFSName", terms.name);
    collect_values_after_key(q, "kMDItemDisplayName", terms.name);
    collect_values_after_key(q, "_kMDItemFileName", terms.name);
    collect_values_after_key(q, "kMDItemTextContent", terms.text);
    collect_values_after_key(q, "kMDItemKind", terms.type);
    collect_values_after_key(q, "kMDItemContentType", terms.type);
    collect_values_after_key(q, "kMDItemContentTypeTree", terms.type);
    collect_values_after_key(q, "_kMDItemGroupId", terms.type);
    terms.any = collect_any_values(q);
    return terms;
}

// Builds the Xapian query of terms that are not empty. The query parser reads
// the database for wildcards, so this runs as the index owner.
Xapian::Query build_query(const Xapian::Database &db, const QueryTerms &terms)
{
    std::vector<Xapian::Query> clauses;

    for (const auto &term : terms.name) {
        clauses.push_back(parse_prefixed(db, term, "S"));
    }

    for (const auto &term : terms.text) {
        clauses.push_back(parse_prefixed(db, term, "B"));
    }

    for (const auto &term : terms.type) {
        clauses.push_back(type_query_for_value(term));
    }

    for (const auto &term : terms.any) {
        Xapian::Query nameq = parse_prefixed(db, term, "S");
        Xapian::Query bodyq = parse_prefixed(db, term, "B");
        clauses.push_back(Xapian::Query(Xapian::Query::OP_OR, nameq, bodyq));
    }

    return Xapian::Query(Xapian::Query::OP_AND, clauses.begin(), clauses.end());
}

enum class QueryAttemptResult {
    Done,
    ModifiedRetry
};

template <typename FilterFn>
bool append_visible_query_matches(const std::vector<std::string> &batch,
                                  const FilterFn &is_visible,
                                  size_t limit,
                                  std::vector<std::string> &out,
                                  int &local_more)
{
    for (const auto &path : batch) {
        if (path.empty() || !is_visible(path.c_str())) {
            continue;
        }

        if (limit > 0 && out.size() >= limit) {
            local_more = 1;
            return true;
        }

        out.push_back(path);
    }

    return false;
}

template <typename FilterFn>
QueryAttemptResult run_query_attempt(const char *db_path,
                                     const char *scope,
                                     const QueryTerms &terms,
                                     size_t offset,
                                     size_t limit,
                                     const FilterFn &is_visible,
                                     std::vector<std::string> &out,
                                     int &local_more,
                                     std::string &modified_err)
{
    try {
        Xapian::doccount cur_offset = static_cast<Xapian::doccount>(offset);
        bool xapian_has_more = true;
        std::optional<Xapian::Database> db;
        {
            IndexOwnerScope owner;
            db.emplace(db_path);
        }

        /*
         * Page through Xapian matches in bounded batches so unlimited
         * queries never request db.get_doccount() in one shot, and
         * filter candidates as the session user BEFORE applying the
         * result limit so unreadable or out-of-scope files cannot starve
         * visible ones.
         */
        while (xapian_has_more) {
            std::vector<std::string> batch;
            batch.reserve(QUERY_PAGE_SIZE);
            {
                IndexOwnerScope owner;
                Xapian::Enquire enquire(*db);
                enquire.set_query(build_query(*db, terms));
                Xapian::MSet matches = enquire.get_mset(cur_offset,
                                                        QUERY_PAGE_SIZE);

                for (auto it = matches.begin(); it != matches.end(); ++it) {
                    std::string path = it.get_document().get_value(VALUE_PATH);
                    batch.push_back(path_in_scope(path, scope) ? path : "");
                }

                xapian_has_more = (matches.size() == QUERY_PAGE_SIZE);
            }
            cur_offset += static_cast<Xapian::doccount>(batch.size());

            if (batch.empty()
                    || append_visible_query_matches(batch, is_visible, limit,
                                                    out, local_more)) {
                break;
            }
        }

        {
            IndexOwnerScope owner;
            db.reset();
        }

        return QueryAttemptResult::Done;
    } catch (const Xapian::DatabaseModifiedError &e) {
        modified_err = e.get_description();
        return QueryAttemptResult::ModifiedRetry;
    }
}

} // namespace

struct sl_xapian_writer {
    std::string db_path;
    std::string volume_path;
    std::string volume_uuid;
    IndexWriter db;
    XapianTransaction tx;
    MagicCookie magic;
    bool magic_ready = false;

    sl_xapian_writer(const std::string &dbp,
                     const std::string &volp,
                     const std::string &volu,
                     int open_flags)
        : db_path(dbp),
          volume_path(volp),
          volume_uuid(volu),
          db(dbp, open_flags),
          tx(db)
    {
    }

    bool ensure_magic(std::string &errmsg)
    {
        if (magic_ready) {
            return true;
        }

        if (!magic.open(errmsg)) {
            return false;
        }

        magic_ready = true;
        return true;
    }
};

extern "C" void sl_xapian_set_fault_hooks(const sl_xapian_fault_hooks_t *hooks)
{
    fault_hooks_slot() = hooks;
}

extern "C" const sl_xapian_fault_hooks_t *sl_xapian_get_fault_hooks(void)
{
    return fault_hooks_slot();
}

extern "C" sl_xapian_status_t sl_xapian_inspect_index(const char *db_path,
                                                      const char *volume_path,
                                                      const char *volume_uuid,
                                                      sl_xapian_index_info_t *info,
                                                      char *errbuf,
                                                      size_t errlen)
{
    if (info != nullptr) {
        memset(info, 0, sizeof(*info));
    }

    try {
        if (db_path == nullptr || volume_path == nullptr) {
            set_error(errbuf, errlen, "missing Xapian database or volume path");
            return SL_XAPIAN_ERROR;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";
        IndexOwnerScope owner;
        int dir_state = classify_unopened_db_dir(db_path);

        if (dir_state == 1) {
            return SL_XAPIAN_NOT_READY;
        }

        if (dir_state < 0) {
            set_error(errbuf, errlen,
                      std::string(db_path) + ": " + strerror(errno));
            return SL_XAPIAN_ERROR;
        }

        Xapian::Database db(db_path);
        std::string schema = db.get_metadata(METADATA_SCHEMA_VERSION);

        if (schema.empty()) {
            return SL_XAPIAN_NOT_READY;
        }

        if (std::string id_error;
                !verify_write_identity(db, volume_path, uuid, id_error)) {
            if (info != nullptr) {
                info->identity_mismatch = true;
            }

            set_error(errbuf, errlen, id_error);
            return SL_XAPIAN_IDENTITY_MISMATCH;
        }

        if (schema != INDEX_SCHEMA_VERSION) {
            return SL_XAPIAN_NOT_READY;
        }

        uint64_t gen = 0;

        if (!parse_uint64_value(db.get_metadata(METADATA_LAST_COMPLETE_GENERATION),
                                gen) || gen == 0) {
            return SL_XAPIAN_NOT_READY;
        }

        if (info != nullptr) {
            uint64_t scan_time = 0;
            uint64_t rdev = 0;
            uint64_t rino = 0;
            info->has_baseline = true;
            info->generation = gen;

            if (parse_uint64_value(db.get_metadata(METADATA_LAST_SCAN_TIME),
                                   scan_time)) {
                info->last_scan_time = static_cast<time_t>(scan_time);
            }

            if (parse_uint64_value(db.get_metadata(METADATA_VOLUME_ROOT_DEV),
                                   rdev)
                    && parse_uint64_value(db.get_metadata(METADATA_VOLUME_ROOT_INO),
                                          rino)) {
                info->root_dev = rdev;
                info->root_ino = rino;
                info->has_root_id = true;
            }

            std::string cov = db.get_metadata(METADATA_COVERAGE);

            if (cov == COVERAGE_COMPLETE) {
                info->coverage = SL_XAPIAN_COVERAGE_COMPLETE;
            } else if (cov == COVERAGE_PARTIAL) {
                info->coverage = SL_XAPIAN_COVERAGE_PARTIAL;
            } else {
                info->coverage = SL_XAPIAN_COVERAGE_NONE;
            }
        }

        return SL_XAPIAN_OK;
    } catch (const Xapian::DatabaseOpeningError &e) {
        /*
         * Distinguish a genuinely missing/uninitialized database (including
         * one where a concurrent builder has created flintlock before writing
         * its iam* header) from real permission or I/O errors so EACCES does
         * not silently trigger a full rebuild.
         */
        IndexOwnerScope owner;

        if (db_path != nullptr && classify_unopened_db_dir(db_path) == 1) {
            return SL_XAPIAN_NOT_READY;
        }

        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" int sl_xapian_index_belongs_to(const char *db_path,
                                          const char *volume_path,
                                          const char *volume_uuid)
{
    try {
        if (db_path == nullptr || volume_path == nullptr) {
            return -1;
        }

        IndexOwnerScope owner;

        if (classify_unopened_db_dir(db_path) == 1) {
            return 1;
        }

        Xapian::Database db(db_path);
        const char *uuid = volume_uuid ? volume_uuid : "";
        std::string errmsg;

        if (!verify_write_identity(db, volume_path, uuid, errmsg)) {
            return 0;
        }

        if (!db.get_metadata(METADATA_VOLUME_ROOT_DEV).empty()
                && !db.get_metadata(METADATA_VOLUME_ROOT_INO).empty()) {
            struct stat root_st;

            if (lstat(volume_path, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
                return -1;
            }

            if (!verify_volume_root_unchanged(db, volume_path, root_st,
                                              errmsg)) {
                return 0;
            }
        }

        return 1;
    } catch (const Xapian::DatabaseOpeningError &) {
        IndexOwnerScope owner;
        return (db_path != nullptr && classify_unopened_db_dir(db_path) == 1)
               ? 1 : -1;
    } catch (...) {
        return -1;
    }
}

extern "C" sl_xapian_status_t sl_xapian_query(const char *db_path,
                                              const char *scope,
                                              const char *qstring,
                                              size_t offset,
                                              size_t limit,
                                              sl_xapian_path_filter_fn filter_cb, //NOSONAR cpp:S5205: extern "C" ABI requires a C function pointer
                                              void *filter_ctx,
                                              char ***paths,
                                              size_t *count,
                                              int *more,
                                              char *errbuf,
                                              size_t errlen)
{
    try {
        if (paths == nullptr || count == nullptr || more == nullptr) {
            set_error(errbuf, errlen, "missing Xapian query output pointer");
            return SL_XAPIAN_ERROR;
        }

        *paths = nullptr;
        *count = 0;
        *more = 0;

        if (db_path == nullptr || scope == nullptr || qstring == nullptr) {
            set_error(errbuf, errlen, "missing Xapian query input");
            return SL_XAPIAN_ERROR;
        }

        QueryTerms terms = collect_query_terms(qstring);

        if (terms.empty()) {
            return SL_XAPIAN_OK;
        }

        auto is_visible = [filter_cb, filter_ctx](const char *path) {
            if (filter_cb != nullptr) {
                return filter_cb(path, filter_ctx);
            }

            struct stat sb;

            return stat(path, &sb) == 0 && unix_path_readable(path, &sb);
        };

        for (unsigned int attempt = 0; attempt <= QUERY_MAX_REOPEN_RETRIES;
                attempt++) {
            std::vector<std::string> out;
            int local_more = 0;

            if (std::string modified_err;
                    run_query_attempt(db_path, scope, terms, offset, limit,
                                      is_visible, out, local_more,
                                      modified_err)
                    == QueryAttemptResult::ModifiedRetry) {
                if (attempt < QUERY_MAX_REOPEN_RETRIES) {
                    continue;
                }

                set_error(errbuf, errlen, modified_err);
                return SL_XAPIAN_ERROR;
            }

            *more = local_more;

            if (out.empty()) {
                return SL_XAPIAN_OK;
            }

            char **arr = static_cast<char **>(calloc(out.size(),
                                                     sizeof(char *)));

            if (arr == nullptr) {
                set_error(errbuf, errlen, "out of memory");
                return SL_XAPIAN_ERROR;
            }

            for (size_t i = 0; i < out.size(); i++) {
                arr[i] = strdup(out[i].c_str());

                if (arr[i] == nullptr) {
                    sl_xapian_free_paths(arr, i);
                    set_error(errbuf, errlen, "out of memory");
                    return SL_XAPIAN_ERROR;
                }
            }

            *paths = arr;
            *count = out.size();
            return SL_XAPIAN_OK;
        }

        set_error(errbuf, errlen, "Xapian database modified too many times");
        return SL_XAPIAN_ERROR;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_open(const char *db_path,
                                                    const char *volume_path,
                                                    const char *volume_uuid,
                                                    bool create_if_missing,
                                                    sl_xapian_writer_t **writer_out,
                                                    char *errbuf,
                                                    size_t errlen)
{
    if (writer_out == nullptr) {
        set_error(errbuf, errlen, "missing Xapian writer output pointer");
        return SL_XAPIAN_ERROR;
    }

    *writer_out = nullptr;

    if (db_path == nullptr || volume_path == nullptr) {
        set_error(errbuf, errlen, "missing Xapian database or volume path");
        return SL_XAPIAN_ERROR;
    }

    const char *uuid = volume_uuid ? volume_uuid : "";
    /* Never pass DB_RETRY_LOCK: no unbounded waits on AFP request paths. */
    int open_flags = create_if_missing ? Xapian::DB_CREATE_OR_OPEN
                     : Xapian::DB_OPEN;

    try {
        auto w = std::make_unique<sl_xapian_writer>(db_path, volume_path, uuid,
                                                    open_flags);

        if (std::string id_error; !w->db.with(
        [&w, &id_error](const Xapian::WritableDatabase & db) {
        return verify_write_identity(db, w->volume_path, w->volume_uuid,
                                     id_error);
        })) {
            set_error(errbuf, errlen, id_error);
            return SL_XAPIAN_IDENTITY_MISMATCH;
        }
        *writer_out = w.release();
        return SL_XAPIAN_OK;
    } catch (const Xapian::DatabaseLockError &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_BUSY;
    } catch (const Xapian::DatabaseOpeningError &e) {
        set_error(errbuf, errlen, e.get_description());
        return create_if_missing ? SL_XAPIAN_ERROR : SL_XAPIAN_NOT_READY;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_upsert_path(
    sl_xapian_writer_t *writer,
    const char *path,
    char *errbuf,
    size_t errlen)
{
    int parent_fd = -1;
    int file_fd = -1;

    try {
        if (writer == nullptr || path == nullptr) {
            return SL_XAPIAN_ERROR;
        }

        if (int injected = fault_walk_errno_for_path(path); injected != 0) {
            set_error(errbuf, errlen,
                      std::string(path) + ": " + strerror(injected));
            return SL_XAPIAN_PARTIAL;
        }

        std::string base_name;
        bool ancestors_public = false;
        bool is_root = false;
        dev_t vol_dev = 0;

        if (std::string nav_err; !open_parent_relative_to_volume(
                    writer->volume_path, path, parent_fd, base_name,
                    ancestors_public, is_root, vol_dev, nav_err)) {
            if (errno == ENOENT || errno == ENOTDIR) {
                std::string unique = unique_term_for_path(path);
                writer->db.with([&unique](Xapian::WritableDatabase & db) {
                    db.delete_document(unique);
                });
                return SL_XAPIAN_OK;
            }

            /*
             * Non-missing errors (EACCES, EIO, etc.) must keep the existing
             * document and ask the caller to publish a recovery request.
             */
            set_error(errbuf, errlen, nav_err);
            return SL_XAPIAN_PARTIAL;
        }

        struct stat st;

        if (int stat_rc = is_root
                          ? lstat(writer->volume_path.c_str(), &st)
                          : fstatat(parent_fd, base_name.c_str(), &st,
                                    AT_SYMLINK_NOFOLLOW);
                stat_rc != 0) {
            int saved_errno = errno;

            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            if (saved_errno == ENOENT || saved_errno == ENOTDIR) {
                std::string unique = unique_term_for_path(path);
                writer->db.with([&unique](Xapian::WritableDatabase & db) {
                    db.delete_document(unique);
                });
                return SL_XAPIAN_OK;
            }

            set_error(errbuf, errlen,
                      std::string(path) + ": " + strerror(saved_errno));
            return SL_XAPIAN_PARTIAL;
        }

        if (st.st_dev != vol_dev) {
            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            return SL_XAPIAN_OK;
        }

        if (std::string magic_error; !writer->ensure_magic(magic_error)) {
            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ")
                      + magic_error);
            return SL_XAPIAN_ERROR;
        }

        struct stat use_st = st;

        if (!is_root && S_ISREG(st.st_mode)) {
            struct stat fst;
            file_fd = open_reg_nofollow(parent_fd, base_name.c_str(), st, fst);

            if (file_fd < 0 && errno == EIO) {
                close(parent_fd);
                parent_fd = -1;
                set_error(errbuf, errlen,
                          std::string(path) + ": " + strerror(EIO));
                return SL_XAPIAN_PARTIAL;
            }

            if (file_fd >= 0) {
                use_st = fst;
            }
        }

        if (parent_fd >= 0) {
            close(parent_fd);
            parent_fd = -1;
        }

        std::string generation = writer->db.with(
        [](const Xapian::WritableDatabase & db) {
            return db.get_metadata(METADATA_LAST_COMPLETE_GENERATION);
        });
        const std::string *gen_ptr = generation.empty() ? nullptr : &generation;
        upsert_document(writer->db, path, use_st, file_fd, ancestors_public,
                        writer->magic.get(), gen_ptr);

        if (file_fd >= 0) {
            close(file_fd);
            file_fd = -1;
        }

        return SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_delete_path(
    sl_xapian_writer_t *writer,
    const char *path,
    char *errbuf,
    size_t errlen)
{
    try {
        if (writer == nullptr || path == nullptr) {
            return SL_XAPIAN_ERROR;
        }

        std::string unique = unique_term_for_path(path);
        writer->db.with([&unique](Xapian::WritableDatabase & db) {
            db.delete_document(unique);
        });
        return SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_delete_prefix(
    sl_xapian_writer_t *writer,
    const char *path,
    char *errbuf,
    size_t errlen)
{
    try {
        if (writer == nullptr || path == nullptr) {
            return SL_XAPIAN_ERROR;
        }

        writer->db.with([path](Xapian::WritableDatabase & db) {
            delete_prefix_documents(db, path);
        });
        return SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_move_file(
    sl_xapian_writer_t *writer,
    const char *oldpath,
    const char *newpath,
    char *errbuf,
    size_t errlen)
{
    if (writer == nullptr || oldpath == nullptr || newpath == nullptr) {
        set_error(errbuf, errlen, "missing Xapian file move input");
        return SL_XAPIAN_ERROR;
    }

    if (sl_xapian_status_t st = sl_xapian_writer_delete_path(writer, oldpath,
                                                             errbuf, errlen);
            st != SL_XAPIAN_OK) {
        return st;
    }

    return sl_xapian_writer_upsert_path(writer, newpath, errbuf, errlen);
}

extern "C" sl_xapian_status_t sl_xapian_writer_move_dir(
    sl_xapian_writer_t *writer,
    const char *oldpath,
    const char *newpath,
    char *errbuf,
    size_t errlen)
{
    int parent_fd = -1;
    int sub_fd = -1;

    try {
        if (writer == nullptr || oldpath == nullptr || oldpath[0] == '\0'
                || newpath == nullptr || newpath[0] == '\0') {
            set_error(errbuf, errlen, "missing Xapian directory move input");
            return SL_XAPIAN_ERROR;
        }

        if (std::string magic_error; !writer->ensure_magic(magic_error)) {
            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ")
                      + magic_error);
            return SL_XAPIAN_ERROR;
        }

        std::string base_name;
        bool ancestors_public = false;
        bool is_root = false;
        dev_t vol_dev = 0;

        if (std::string nav_err; !open_parent_relative_to_volume(
                    writer->volume_path, newpath, parent_fd, base_name,
                    ancestors_public, is_root, vol_dev, nav_err)) {
            set_error(errbuf, errlen, nav_err);
            return SL_XAPIAN_ERROR;
        }

        struct stat sub_st;

        sub_fd = is_root
                 ? open_dir_nofollow(AT_FDCWD, writer->volume_path.c_str(),
                                     sub_st)
                 : open_dir_nofollow(parent_fd, base_name.c_str(), sub_st);

        if (parent_fd >= 0) {
            close(parent_fd);
            parent_fd = -1;
        }

        if (sub_fd < 0) {
            set_error(errbuf, errlen,
                      std::string(newpath) + ": " + strerror(errno));
            return SL_XAPIAN_ERROR;
        }

        std::string generation = writer->db.with(
        [](const Xapian::WritableDatabase & db) {
            return db.get_metadata(METADATA_LAST_COMPLETE_GENERATION);
        });
        const std::string *gen_ptr = generation.empty() ? nullptr : &generation;
        writer->db.with([oldpath](Xapian::WritableDatabase & db) {
            delete_prefix_documents(db, oldpath);
        });
        int walk_fd = sub_fd;
        sub_fd = -1;

        if (std::string walk_error; !walk_subtree_dir(
                    writer->db, walk_fd, newpath, sub_st, vol_dev,
                    ancestors_public, writer->magic.get(), gen_ptr,
                    walk_error)) {
            set_error(errbuf, errlen,
                      std::string("could not reindex moved subtree: ")
                      + walk_error);
            return SL_XAPIAN_ERROR;
        }

        return SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_reconcile(
    sl_xapian_writer_t *writer,
    bool *partial_out,
    char *errbuf,
    size_t errlen)
{
    int root_fd = -1;

    if (partial_out != nullptr) {
        *partial_out = false;
    }

    try {
        if (writer == nullptr) {
            set_error(errbuf, errlen, "missing Xapian writer handle");
            return SL_XAPIAN_ERROR;
        }

        if (std::string magic_error; !writer->ensure_magic(magic_error)) {
            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ")
                      + magic_error);
            return SL_XAPIAN_ERROR;
        }

        struct stat root_st;

        root_fd = open_dir_nofollow(AT_FDCWD, writer->volume_path.c_str(),
                                    root_st);

        if (root_fd < 0) {
            set_error(errbuf, errlen,
                      writer->volume_path + ": " + strerror(errno));
            return SL_XAPIAN_ERROR;
        }

        /*
         * Guard against a replaced or remounted volume root: if a previous
         * scan recorded st_dev/st_ino and they no longer match, fail rather
         * than replacing the index with an empty or unrelated tree.
         */
        if (std::string root_mismatch_err; !writer->db.with(
        [&root_st, &writer, &root_mismatch_err](const Xapian::WritableDatabase & db) {
        return verify_volume_root_unchanged(db, writer->volume_path,
                                            root_st, root_mismatch_err);
        })) {
            close(root_fd);
            root_fd = -1;
            set_error(errbuf, errlen, root_mismatch_err);
            return SL_XAPIAN_ERROR;
        }
        std::string generation = writer->db.with(
        [](const Xapian::WritableDatabase & db) {
            return next_generation_id(db);
        });
        std::string walk_error;
        bool partial = false;
        int walk_fd = root_fd;
        root_fd = -1;

        if (!walk_volume_dir(writer->db, walk_fd, writer->volume_path, root_st,
                             root_st.st_dev, true, writer->magic.get(),
                             generation, partial, walk_error)) {
            set_error(errbuf, errlen,
                      std::string("could not reconcile Xapian index: ")
                      + walk_error);
            return SL_XAPIAN_ERROR;
        }

        writer->db.with([&writer, &root_st, &generation,
        partial](Xapian::WritableDatabase & db) {
            delete_stale_documents(db, writer->volume_path, generation);
            set_scan_metadata(db, writer->volume_path, writer->volume_uuid,
                              root_st.st_dev, root_st.st_ino, generation,
                              partial);
        });

        if (partial_out != nullptr) {
            *partial_out = partial;
        }

        return partial ? SL_XAPIAN_PARTIAL : SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" sl_xapian_status_t sl_xapian_writer_commit(
    sl_xapian_writer_t *writer,
    char *errbuf,
    size_t errlen)
{
    try {
        if (writer == nullptr) {
            set_error(errbuf, errlen, "missing Xapian writer handle");
            return SL_XAPIAN_ERROR;
        }

        if (const sl_xapian_fault_hooks_t *hooks = fault_hooks_slot();
                hooks != nullptr && hooks->before_commit != nullptr) {
            hooks->before_commit(hooks->hook_ctx);
        }

        writer->tx.commit();
        return SL_XAPIAN_OK;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return SL_XAPIAN_ERROR;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return SL_XAPIAN_ERROR;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return SL_XAPIAN_ERROR;
    }
}

extern "C" void sl_xapian_writer_close(sl_xapian_writer_t *writer)
{
    std::unique_ptr<sl_xapian_writer> {writer}.reset();
}

extern "C" void sl_xapian_free_paths(char **paths, size_t count)
{
    if (paths == nullptr) {
        return;
    }

    for (size_t i = 0; i < count; i++) {
        free(paths[i]);
    }

    free(paths);
}
