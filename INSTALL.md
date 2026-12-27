# Netatalk Installation

This guide covers installing Netatalk from source on UNIX-like operating systems.

Netatalk uses the [Meson](https://mesonbuild.com/) build system with
[Ninja](https://ninja-build.org/) as the backend.

Meson only supports out-of-tree builds, and must be passed a directory to put
built and generated sources into. We'll call that directory "build" here. It's
recommended to create a separate build directory for each configuration you
might want to use.

## Get the source code

To build from a release tarball, download and unpack the tarball.

```shell
tar xjf netatalk-*.tar.xz                               # unpack the sources
cd netatalk-*                                           # change to the toplevel directory
```

To build from the Netatalk GitHub repo, make sure you have Git installed,
then clone the source tree.

```shell
git clone https://github.com/netatalk/netatalk.git      # clone the repository
cd netatalk                                             # change to the repo directory
```

## Install software dependencies

At this point, you need to install the software dependencies for building
and running Netatalk.

This list is not exhaustive, and you may need to install additional software
depending on your platform and configuration. See the
[Compilation](https://netatalk.io/compilation)
documentation for more details.

### Required

These are the libraries that are hard requirements for netatalk.

| Package      | Details |
|--------------|---------|
| bstring      | built as subproject when shared library not found |
| iniparser    | v3.1 or later |
| libevent2 **OR** libev |  |
| libgcrypt    | v1.2.3 or later |
| sqlite3      | v3.31.0 or later; the sqlite CNID backend |

### Required for Build Environment

In order to build netatalk from source code, the following components are
required at the bare minimum.

| Package    | Details |
|------------|---------|
| C compiler | clang or gcc are recommended |
| meson      | v0.62.0 or later |
| ninja      | often packaged as `ninja-build` |

### Optional Features

| Package      | Details |
|--------------|---------|
| avahi **OR** mDNSresponder | Zeroconf support |
| cmark **OR** cmark-gfm **OR** pandoc | generating documentation |
| cracklib and cracklib dictionary | password strength check in afppasswd |
| Doxygen                    | v1.17.0 or later; generating developer documentation |
| Kerberos V                 | krbV UAM support |
| libacl                     | ACL support |
| libldap                    | LDAP support |
| libpam                     | PAM support |
| libtirpc **OR** libquota   | Quota support |
| libunwind                  | symbolized backtraces when a daemon crashes |
| mysql-client **OR** mariadb-client | mysql CNID backend |
| Perl                       | v5.14 or later; utility programs and build system support scripts |
| po4a                       | localization of documentation |
| stuffit-ffi                | StuffIt support in `nad` |
| talloc                     | Spotlight support |
| tcpwrap                    | TCP wrapper support |
| [UnicodeData.txt](https://www.unicode.org/Public/UNIDATA/UnicodeData.txt) | regenerating Unicode lookup tables |

### Optional Spotlight Backends

In order to enable more advanced Spotlight (Finder search) functionality such as content searching or metadata,
install the dependencies for one of the following search backends.

#### LocalSearch

| Package                    | Details |
|----------------------------|---------|
| bison                      | or compatible Yacc parser |
| D-Bus daemon               |  |
| DConf                      | sometimes packaged as `dconf-cli` |
| GLib 2 and GIO             |  |
| flex                       | or compatible lexer |
| localsearch **OR** tracker | v3.0 or later |
| tinysparql                 |  |

#### Xapian

| Package      | Details |
|--------------|---------|
| C++ compiler | clang++ or g++ are recommended |
| libmagic     | MIME type detection; sometimes packaged as `file` |
| xapian-core  |  |

## Build the software

Use the `meson` command to compile and install Netatalk.

```shell
meson setup build                                       # configure the build
meson compile -C build                                  # build Netatalk

# Become root and install

sudo meson install -C build                             # install Netatalk
```

To uninstall Netatalk:

```shell
sudo ninja -C build uninstall                           # uninstall Netatalk
```

To test (requires the `-Dwith-tests=true` flag at configure time):

```shell
cd build && meson test
```

## Configuration flags

When using Meson, to review the options which Meson chose, run:

```shell
meson configure
```

With additional arguments the `meson setup build` command can be used to
configure Netatalk according to user preference. All generic options passed to
this command take the form `-Doption=value`.

For example, to install Netatalk in a specific location:

```shell
meson setup build -Dprefix=/tmp/install
```

By default meson enables all Netatalk features if their dependencies are available.
However, many features can be enabled or disabled at configure time.

If meson cannot find the some required dependencies at configure time then the
user can also specify the path a library if it is installed in an unconventional
location.

Netatalk builds with the compiler and linker hardening flags that the
toolchain supports: stack protection and read-only relocations bound at load
time. With `-Db_sanitize=none`, and an `-Doptimization` other than `0` or
`plain`, the build also gets `_FORTIFY_SOURCE`, unless the compiler or the
build flags already set it. A build that sets hardening flags itself, for
example a distribution package, can turn them off with
`meson setup build -Dwith-hardening=false`.

The ClearTxt, Randnum and DHX authentication modules protect a password poorly
or not at all, so the build leaves them out. Mac OS X before 10.2, Classic Mac
OS and Apple II clients have no other login with a password: to serve them, or
to print with a password through `papd`, use
`meson setup build -Dwith-insecure-uams=true`.

Please see [meson_options.txt](https://github.com/Netatalk/netatalk/blob/main/meson_options.txt)
for full details of all Netatalk-specific options,
and the [Meson documentation](https://mesonbuild.com/Builtin-options.html)
for details of generic Meson options.
