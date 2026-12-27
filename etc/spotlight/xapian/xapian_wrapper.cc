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
#include <optional>
#include <sstream>
#include <string>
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
const size_t QUERY_MAX_CANDIDATES = 100000;
const char METADATA_SCHEMA_VERSION[] = "netatalk.schema_version";
const char METADATA_VOLUME_UUID[] = "netatalk.volume_uuid";
const char METADATA_VOLUME_PATH[] = "netatalk.volume_path";
const char METADATA_LAST_COMPLETE_GENERATION[] =
    "netatalk.last_complete_generation";
const char METADATA_RECONCILE_IN_PROGRESS[] =
    "netatalk.reconcile_in_progress";
const char METADATA_DIRTY[] = "netatalk.dirty";
const char INDEX_SCHEMA_VERSION[] = "1";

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

    void cancel()
    {
        db.with([](Xapian::WritableDatabase & w) {
            w.cancel_transaction();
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
    uint64_t in_progress = 0;
    parse_uint64_value(db.get_metadata(METADATA_LAST_COMPLETE_GENERATION), last);
    parse_uint64_value(db.get_metadata(METADATA_RECONCILE_IN_PROGRESS),
                       in_progress);
    return number_value(std::max(last, in_progress) + 1);
}

bool truthy_metadata(const std::string &value)
{
    return value == "1" || value == "true" || value == "yes";
}

bool index_metadata_valid(const Xapian::Database &db,
                          const std::string &volume_path,
                          const std::string &volume_uuid)
{
    if (db.get_metadata(METADATA_SCHEMA_VERSION) != INDEX_SCHEMA_VERSION) {
        return false;
    }

    if (db.get_metadata(METADATA_VOLUME_PATH) != volume_path) {
        return false;
    }

    if (!volume_uuid.empty()
            && db.get_metadata(METADATA_VOLUME_UUID) != volume_uuid) {
        return false;
    }

    if (db.get_metadata(METADATA_LAST_COMPLETE_GENERATION).empty()) {
        return false;
    }

    if (!db.get_metadata(METADATA_RECONCILE_IN_PROGRESS).empty()) {
        return false;
    }

    return !truthy_metadata(db.get_metadata(METADATA_DIRTY));
}

void set_complete_metadata(Xapian::WritableDatabase &db,
                           const std::string &volume_path,
                           const std::string &volume_uuid,
                           const std::string &generation)
{
    db.set_metadata(METADATA_SCHEMA_VERSION, INDEX_SCHEMA_VERSION);
    db.set_metadata(METADATA_VOLUME_UUID, volume_uuid);
    db.set_metadata(METADATA_VOLUME_PATH, volume_path);
    db.set_metadata(METADATA_LAST_COMPLETE_GENERATION, generation);
    db.set_metadata(METADATA_RECONCILE_IN_PROGRESS, "");
    db.set_metadata(METADATA_DIRTY, "0");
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
    ssize_t nsz = fgetxattr(fd, "system.nfs4_acl", nullptr, 0);

    if (nsz >= 0) {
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
    std::string stored_schema = db.get_metadata(METADATA_SCHEMA_VERSION);

    if (stored_schema.empty()) {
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
 */
bool walk_volume_dir(IndexWriter &db,
                     int dir_fd,
                     const std::string &path,
                     const struct stat &dir_st,
                     dev_t volume_dev,
                     bool ancestors_public,
                     magic_t magic,
                     const std::string &generation,
                     std::string &errmsg)
{
    if (dir_st.st_dev != volume_dev) {
        close(dir_fd);
        return true;
    }

    upsert_document(db, path, dir_st, -1, ancestors_public, magic, &generation);
    bool this_public = ancestors_public && dir_fd_is_public(dir_fd, dir_st);
    DIR *dir = fdopendir(dir_fd);

    if (dir == nullptr) {
        close(dir_fd);
        preserve_existing_documents(db, path, generation);
        return true;
    }

    int dfd = dirfd(dir);
    const struct dirent *de;

    for (;;) {
        errno = 0;
        de = readdir(dir);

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
        struct stat st;

        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            preserve_existing_documents(db, child, generation);
            continue;
        }

        if (st.st_dev != volume_dev) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            struct stat child_st;
            int child_fd = open_dir_nofollow(dfd, de->d_name, child_st);

            if (child_fd < 0) {
                preserve_existing_documents(db, child, generation);
                continue;
            }

            if (child_st.st_dev != st.st_dev || child_st.st_ino != st.st_ino) {
                close(child_fd);
                preserve_existing_documents(db, child, generation);
                continue;
            }

            if (!walk_volume_dir(db, child_fd, child, child_st, volume_dev,
                                 this_public, magic, generation, errmsg)) {
                closedir(dir);
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            struct stat fst;
            int file_fd = open_reg_nofollow(dfd, de->d_name, st, fst);
            const struct stat &use_st = file_fd >= 0 ? fst : st;
            upsert_document(db, child, use_st, file_fd, this_public, magic,
                            &generation);

            if (file_fd >= 0) {
                close(file_fd);
            }
        } else {
            /* Symlinks and special files are not indexed */
            upsert_document(db, child, st, -1, false, magic, &generation);
        }
    }

    if (errno != 0) {
        preserve_existing_documents(db, path, generation);
    }

    closedir(dir);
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
    if (dir_st.st_dev != volume_dev) {
        close(dir_fd);
        return true;
    }

    upsert_document(db, path, dir_st, -1, ancestors_public, magic, generation);
    bool this_public = ancestors_public && dir_fd_is_public(dir_fd, dir_st);
    DIR *dir = fdopendir(dir_fd);

    if (dir == nullptr) {
        int saved_errno = errno;
        close(dir_fd);
        errmsg = path + ": " + strerror(saved_errno);
        return false;
    }

    int dfd = dirfd(dir);
    const struct dirent *de;

    for (;;) {
        errno = 0;
        de = readdir(dir);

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
        struct stat st;

        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            errmsg = child + ": " + strerror(errno);
            closedir(dir);
            return false;
        }

        if (st.st_dev != volume_dev) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            struct stat child_st;
            int child_fd = open_dir_nofollow(dfd, de->d_name, child_st);

            if (child_fd < 0) {
                errmsg = child + ": " + strerror(errno);
                closedir(dir);
                return false;
            }

            if (child_st.st_dev != st.st_dev || child_st.st_ino != st.st_ino) {
                close(child_fd);
                errmsg = child + ": directory changed during walk";
                closedir(dir);
                return false;
            }

            if (!walk_subtree_dir(db, child_fd, child, child_st, volume_dev,
                                  this_public, magic, generation, errmsg)) {
                closedir(dir);
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            struct stat fst;
            int file_fd = open_reg_nofollow(dfd, de->d_name, st, fst);
            const struct stat &use_st = file_fd >= 0 ? fst : st;
            upsert_document(db, child, use_st, file_fd, this_public, magic,
                            generation);

            if (file_fd >= 0) {
                close(file_fd);
            }
        } else {
            upsert_document(db, child, st, -1, false, magic, generation);
        }
    }

    if (errno != 0) {
        errmsg = path + ": " + strerror(errno);
        closedir(dir);
        return false;
    }

    closedir(dir);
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

void mark_dirty(Xapian::WritableDatabase &db)
{
    db.set_metadata(METADATA_DIRTY, "1");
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

} // namespace

extern "C" int sl_xapian_reconcile(const char *db_path,
                                   const char *volume_path,
                                   const char *volume_uuid,
                                   char *errbuf,
                                   size_t errlen)
{
    int root_fd = -1;

    try {
        std::string magic_error;
        MagicCookie magic;

        if (db_path == nullptr || volume_path == nullptr) {
            set_error(errbuf, errlen, "missing Xapian database or volume path");
            return -1;
        }

        if (!magic.open(magic_error)) {
            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ") + magic_error);
            return -1;
        }

        struct stat root_st;

        root_fd = open_dir_nofollow(AT_FDCWD, volume_path, root_st);

        if (root_fd < 0) {
            set_error(errbuf, errlen,
                      std::string(volume_path) + ": " + strerror(errno));
            return -1;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";
        IndexWriter db(db_path, Xapian::DB_CREATE_OR_OPEN);
        std::string id_error;
        bool id_ok = db.with([volume_path, uuid,
        &id_error](const Xapian::WritableDatabase & w) {
            return verify_write_identity(w, volume_path, uuid, id_error);
        });

        if (!id_ok) {
            close(root_fd);
            root_fd = -1;
            set_error(errbuf, errlen, id_error);
            return -1;
        }

        std::string generation = db.with([](const Xapian::WritableDatabase & w) {
            return next_generation_id(w);
        });
        std::string walk_error;
        XapianTransaction tx(db);
        db.with([&generation](Xapian::WritableDatabase & w) {
            w.set_metadata(METADATA_RECONCILE_IN_PROGRESS, generation);
            w.set_metadata(METADATA_DIRTY, "1");
        });
        /* walk_volume_dir takes ownership of root_fd */
        int walk_fd = root_fd;
        root_fd = -1;

        if (!walk_volume_dir(db, walk_fd, volume_path, root_st, root_st.st_dev,
                             true, magic.get(), generation, walk_error)) {
            tx.cancel();
            set_error(errbuf, errlen,
                      std::string("could not reconcile Xapian index: ")
                      + walk_error);
            return -1;
        }

        db.with([volume_path, uuid, &generation](Xapian::WritableDatabase & w) {
            delete_stale_documents(w, volume_path, generation);
            set_complete_metadata(w, volume_path, uuid, generation);
        });
        tx.commit();
        return 0;
    } catch (const Xapian::Error &e) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        if (root_fd >= 0) {
            close(root_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
}

extern "C" int sl_xapian_index_ready(const char *db_path,
                                     const char *volume_path,
                                     const char *volume_uuid,
                                     char *errbuf,
                                     size_t errlen)
{
    try {
        if (db_path == nullptr || volume_path == nullptr) {
            set_error(errbuf, errlen, "missing Xapian database or volume path");
            return -1;
        }

        IndexOwnerScope owner;
        Xapian::Database db(db_path);
        const char *uuid = volume_uuid ? volume_uuid : "";
        bool ready = index_metadata_valid(db, volume_path, uuid);
        return ready ? 1 : 0;
    } catch (const Xapian::DatabaseOpeningError &) {
        return 0;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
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
        Xapian::Database db(db_path);
        const char *uuid = volume_uuid ? volume_uuid : "";
        std::string errmsg;
        return verify_write_identity(db, volume_path, uuid, errmsg) ? 1 : 0;
    } catch (const Xapian::DatabaseOpeningError &) {
        /* No valid database inside the directory: safe to clean up */
        return 1;
    } catch (...) {
        return -1;
    }
}

extern "C" int sl_xapian_query(const char *db_path,
                               const char *scope,
                               const char *qstring,
                               size_t offset,
                               size_t limit,
                               sl_xapian_path_filter_fn filter_cb,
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
            return -1;
        }

        *paths = nullptr;
        *count = 0;
        *more = 0;

        if (db_path == nullptr || scope == nullptr || qstring == nullptr) {
            set_error(errbuf, errlen, "missing Xapian query input");
            return -1;
        }

        QueryTerms terms = collect_query_terms(qstring);

        if (terms.empty()) {
            return 0;
        }

        std::vector<std::string> out;
        Xapian::doccount cur_offset = static_cast<Xapian::doccount>(offset);
        size_t examined = 0;
        bool xapian_has_more = true;

        /*
         * Page through Xapian matches in bounded batches so unlimited queries
         * never request db.get_doccount() in one shot, and filter candidates as
         * the session user BEFORE applying the result limit so unreadable files
         * cannot starve visible results.
         */
        while (xapian_has_more) {
            if (examined >= QUERY_MAX_CANDIDATES) {
                *more = 1;
                break;
            }

            Xapian::doccount remaining_cap = static_cast<Xapian::doccount>(
                                                 QUERY_MAX_CANDIDATES - examined);
            Xapian::doccount batch_size = std::min(QUERY_PAGE_SIZE,
                                                   remaining_cap);
            std::vector<std::string> batch;
            batch.reserve(batch_size);
            {
                IndexOwnerScope owner;
                Xapian::Database db(db_path);
                Xapian::Enquire enquire(db);
                enquire.set_query(build_query(db, terms));
                Xapian::MSet matches = enquire.get_mset(cur_offset, batch_size);

                for (auto it = matches.begin(); it != matches.end(); ++it) {
                    std::string path = it.get_document().get_value(VALUE_PATH);
                    batch.push_back(path_in_scope(path, scope) ? path : "");
                }

                xapian_has_more = (matches.size() == batch_size);
            }
            cur_offset += static_cast<Xapian::doccount>(batch.size());
            examined += batch.size();

            if (batch.empty()) {
                break;
            }

            /* Session-credential filtering runs outside IndexOwnerScope. */
            bool hit_limit = false;

            for (const auto &path : batch) {
                if (path.empty()) {
                    continue;
                }

                bool visible = false;

                if (filter_cb != nullptr) {
                    visible = filter_cb(path.c_str(), filter_ctx);
                } else {
                    struct stat sb;
                    visible = (stat(path.c_str(), &sb) == 0
                               && unix_path_readable(path.c_str(), &sb));
                }

                if (!visible) {
                    continue;
                }

                if (limit > 0 && out.size() >= limit) {
                    *more = 1;
                    hit_limit = true;
                    break;
                }

                out.push_back(path);
            }

            if (hit_limit) {
                break;
            }
        }

        if (out.empty()) {
            return 0;
        }

        char **arr = static_cast<char **>(calloc(out.size(), sizeof(char *)));

        if (arr == nullptr) {
            set_error(errbuf, errlen, "out of memory");
            return -1;
        }

        for (size_t i = 0; i < out.size(); i++) {
            arr[i] = strdup(out[i].c_str());

            if (arr[i] == nullptr) {
                sl_xapian_free_paths(arr, i);
                set_error(errbuf, errlen, "out of memory");
                return -1;
            }
        }

        *paths = arr;
        *count = out.size();
        return 0;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
}

extern "C" int sl_xapian_upsert_path(const char *db_path,
                                     const char *volume_path,
                                     const char *volume_uuid,
                                     const char *path,
                                     char *errbuf,
                                     size_t errlen)
{
    int parent_fd = -1;
    int file_fd = -1;

    try {
        std::string magic_error;
        MagicCookie magic;

        if (db_path == nullptr || volume_path == nullptr || path == nullptr) {
            return 0;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";
        std::string base_name;
        bool ancestors_public = false;
        bool is_root = false;
        dev_t vol_dev = 0;
        std::string nav_err;

        if (!open_parent_relative_to_volume(volume_path, path, parent_fd,
                                            base_name, ancestors_public,
                                            is_root, vol_dev, nav_err)) {
            if (errno == ENOENT || errno == ENOTDIR) {
                return sl_xapian_delete_path(db_path, volume_path, uuid, path,
                                             errbuf, errlen);
            }

            set_error(errbuf, errlen, nav_err);
            return -1;
        }

        struct stat st;

        int stat_rc = is_root ? lstat(volume_path, &st)
                      : fstatat(parent_fd, base_name.c_str(), &st,
                                AT_SYMLINK_NOFOLLOW);

        if (stat_rc != 0) {
            int saved_errno = errno;

            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            if (saved_errno == ENOENT || saved_errno == ENOTDIR) {
                return sl_xapian_delete_path(db_path, volume_path, uuid, path,
                                             errbuf, errlen);
            }

            set_error(errbuf, errlen,
                      std::string(path) + ": " + strerror(saved_errno));
            return -1;
        }

        if (st.st_dev != vol_dev) {
            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            return 0;
        }

        if (!magic.open(magic_error)) {
            if (parent_fd >= 0) {
                close(parent_fd);
                parent_fd = -1;
            }

            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ") + magic_error);
            return -1;
        }

        struct stat use_st = st;

        if (!is_root && S_ISREG(st.st_mode)) {
            struct stat fst;
            file_fd = open_reg_nofollow(parent_fd, base_name.c_str(), st, fst);

            if (file_fd >= 0) {
                use_st = fst;
            }
        }

        if (parent_fd >= 0) {
            close(parent_fd);
            parent_fd = -1;
        }

        IndexWriter db(db_path, Xapian::DB_CREATE_OR_OPEN);
        std::string id_error;
        bool id_ok = db.with([volume_path, uuid,
        &id_error](const Xapian::WritableDatabase & w) {
            return verify_write_identity(w, volume_path, uuid, id_error);
        });

        if (!id_ok) {
            if (file_fd >= 0) {
                close(file_fd);
                file_fd = -1;
            }

            set_error(errbuf, errlen, id_error);
            return -1;
        }

        upsert_document(db, path, use_st, file_fd, ancestors_public,
                        magic.get());

        if (file_fd >= 0) {
            close(file_fd);
            file_fd = -1;
        }

        db.with([](Xapian::WritableDatabase & w) {
            w.commit();
        });
        return 0;
    } catch (const Xapian::Error &e) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        if (file_fd >= 0) {
            close(file_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
}

extern "C" int sl_xapian_delete_path(const char *db_path,
                                     const char *volume_path,
                                     const char *volume_uuid,
                                     const char *path,
                                     char *errbuf,
                                     size_t errlen)
{
    try {
        if (db_path == nullptr || volume_path == nullptr || path == nullptr) {
            return 0;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";
        IndexOwnerScope owner;
        Xapian::WritableDatabase db(db_path, Xapian::DB_CREATE_OR_OPEN);
        std::string id_error;

        if (!verify_write_identity(db, volume_path, uuid, id_error)) {
            set_error(errbuf, errlen, id_error);
            return -1;
        }

        db.delete_document(unique_term_for_path(path));
        db.commit();
        return 0;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
}

extern "C" int sl_xapian_delete_prefix(const char *db_path,
                                       const char *volume_path,
                                       const char *volume_uuid,
                                       const char *path,
                                       char *errbuf,
                                       size_t errlen)
{
    try {
        if (db_path == nullptr || volume_path == nullptr || path == nullptr) {
            return 0;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";
        IndexOwnerScope owner;
        Xapian::WritableDatabase db(db_path, Xapian::DB_CREATE_OR_OPEN);
        std::string id_error;

        if (!verify_write_identity(db, volume_path, uuid, id_error)) {
            set_error(errbuf, errlen, id_error);
            return -1;
        }

        delete_prefix_documents(db, path);
        db.commit();
        return 0;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
}

extern "C" int sl_xapian_reindex_subtree(const char *db_path,
                                         const char *volume_path,
                                         const char *volume_uuid,
                                         const char *path,
                                         const char *oldpath,
                                         char *errbuf,
                                         size_t errlen)
{
    int parent_fd = -1;
    int sub_fd = -1;

    try {
        std::string magic_error;
        MagicCookie magic;

        if (db_path == nullptr || volume_path == nullptr
                || path == nullptr || path[0] == '\0'
                || oldpath == nullptr || oldpath[0] == '\0') {
            set_error(errbuf, errlen, "missing Xapian subtree reindex input");
            return -1;
        }

        const char *uuid = volume_uuid ? volume_uuid : "";

        if (!magic.open(magic_error)) {
            set_error(errbuf, errlen,
                      std::string("could not initialize libmagic: ") + magic_error);
            sl_xapian_mark_dirty(db_path, nullptr, 0);
            return -1;
        }

        std::string base_name;
        bool ancestors_public = false;
        bool is_root = false;
        dev_t vol_dev = 0;
        std::string nav_err;

        if (!open_parent_relative_to_volume(volume_path, path, parent_fd,
                                            base_name, ancestors_public,
                                            is_root, vol_dev, nav_err)) {
            set_error(errbuf, errlen, nav_err);
            sl_xapian_mark_dirty(db_path, nullptr, 0);
            return -1;
        }

        struct stat sub_st;

        sub_fd = is_root
                 ? open_dir_nofollow(AT_FDCWD, volume_path, sub_st)
                 : open_dir_nofollow(parent_fd, base_name.c_str(), sub_st);

        if (parent_fd >= 0) {
            close(parent_fd);
            parent_fd = -1;
        }

        if (sub_fd < 0) {
            set_error(errbuf, errlen,
                      std::string(path) + ": " + strerror(errno));
            sl_xapian_mark_dirty(db_path, nullptr, 0);
            return -1;
        }

        IndexWriter db(db_path, Xapian::DB_CREATE_OR_OPEN);
        std::string id_error;
        bool id_ok = db.with([volume_path, uuid,
        &id_error](const Xapian::WritableDatabase & w) {
            return verify_write_identity(w, volume_path, uuid, id_error);
        });

        if (!id_ok) {
            close(sub_fd);
            sub_fd = -1;
            set_error(errbuf, errlen, id_error);
            return -1;
        }

        std::string generation = db.with([](const Xapian::WritableDatabase & w) {
            return w.get_metadata(METADATA_LAST_COMPLETE_GENERATION);
        });
        const std::string *generation_ptr = generation.empty() ? nullptr : &generation;
        std::string walk_error;
        XapianTransaction tx(db);
        db.with([oldpath](Xapian::WritableDatabase & w) {
            delete_prefix_documents(w, oldpath);
        });
        int walk_fd = sub_fd;
        sub_fd = -1;

        if (!walk_subtree_dir(db, walk_fd, path, sub_st, vol_dev,
                              ancestors_public, magic.get(),
                              generation_ptr, walk_error)) {
            tx.cancel();
            db.with([](Xapian::WritableDatabase & w) {
                mark_dirty(w);
                w.commit();
            });
            set_error(errbuf, errlen,
                      std::string("could not reindex moved subtree: ") + walk_error);
            return -1;
        }

        tx.commit();
        return 0;
    } catch (const Xapian::Error &e) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.get_description());
        sl_xapian_mark_dirty(db_path, nullptr, 0);
        return -1;
    } catch (const std::exception &e) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, e.what());
        sl_xapian_mark_dirty(db_path, nullptr, 0);
        return -1;
    } catch (...) {
        if (sub_fd >= 0) {
            close(sub_fd);
        }

        if (parent_fd >= 0) {
            close(parent_fd);
        }

        set_error(errbuf, errlen, "unknown Xapian exception");
        sl_xapian_mark_dirty(db_path, nullptr, 0);
        return -1;
    }
}

extern "C" int sl_xapian_mark_dirty(const char *db_path,
                                    char *errbuf,
                                    size_t errlen)
{
    try {
        if (db_path == nullptr) {
            set_error(errbuf, errlen, "missing Xapian database path");
            return -1;
        }

        IndexOwnerScope owner;
        Xapian::WritableDatabase db(db_path, Xapian::DB_CREATE_OR_OPEN);
        mark_dirty(db);
        db.commit();
        return 0;
    } catch (const Xapian::Error &e) {
        set_error(errbuf, errlen, e.get_description());
        return -1;
    } catch (const std::exception &e) {
        set_error(errbuf, errlen, e.what());
        return -1;
    } catch (...) {
        set_error(errbuf, errlen, "unknown Xapian exception");
        return -1;
    }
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
