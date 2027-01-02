#!/usr/bin/env bash

# from https://github.com/docker-library/pypy/blob/master/2.7/bookworm/Dockerfile
# modified for ci runs, not docker images

##see: https://github.com/docker-library/pypy/blob/7f50f551e84015bc2c26560e651409828be43e20/2.7/bookworm/Dockerfile
#and also: https://github.com/docker-library/pypy/blob/7f50f551e84015bc2c26560e651409828be43e20/2.7/trixie/Dockerfile

set -eux
set -o pipefail

export PATH="/opt/pypy/bin:$PATH"

# http://bugs.python.org/issue19846
# > At the moment, setting "LANG=C" on a Linux system *fundamentally breaks Python 3*, and that's not OK.
export LANG="C.UTF-8"

# Python 2.7.18
PYPY_VERSION="8.1.1"

DPKG_ARCH="$(dpkg --print-architecture)"
case "${DPKG_ARCH##*-}" in
'amd64')
    url='https://downloads.python.org/pypy/pypy2.7-v8.1.1-linux64.tar.gz'
    sha256='7f5b4e888da76bdf4c0e4d13a6bb978650b2d47bd715c89c72e7492808ba5812'
    ;;
'arm64')
    url='https://downloads.python.org/pypy/pypy2.7-v8.1.1-aarch64.tar.gz'
    sha256='a5b9128dfb83aa008c02efc2aa34f2185286644f04b5c7780b01d7b7638f4bb7'
    ;;
'i386')
    url='https://downloads.python.org/pypy/pypy2.7-v8.1.1-linux32.tar.gz'
    sha256='fbd6857832a54ad01eb55dd23155be9124cc1d9b0afa7b5fe1adcb08e9121f3b'
    ;;
*)
    echo >&2 "error: current architecture ($DPKG_ARCH) does not have a corresponding PyPy $PYPY_VERSION binary release"
    exit 1
    ;;
esac

# gitlab vs github CI

sudo_wrapper() {
    "$@"
}

# Set SUDO to "sudo" if it's available, else to an empty string
if command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
else
    SUDO="sudo_wrapper"
fi

"$SUDO" apt-get update

# install needed things, install before saveing savedAptMark
"$SUDO" apt-get install -y --no-install-recommends \
    wget \
    ca-certificates \
    bzip2

savedAptMark="$(apt-mark showmanual)"

"$SUDO" apt-get update

# sometimes "pypy" (or associated .so files) has dynamic links to different system libraries
# we install them here, and then use "ldd" further down to only keep what we actually need (which might even differ per architecture)
"$SUDO" apt-get install -y --no-install-recommends \
    libexpat1 \
    libncurses6 \
    libfreetype6
# (so we'll add them temporarily, then use "ldd" later to determine which to keep based on usage per architecture)

wget -O pypy.tar.gz "$url" --progress=dot:giga
echo "$sha256 *pypy.tar.gz" | sha256sum --check --strict -
mkdir -p /opt/pypy
tar -xzC /opt/pypy --strip-components=1 -f pypy.tar.gz
find /opt/pypy/lib* -depth -type d -a \( -name test -o -name tests \) -exec rm -rf '{}' +
rm pypy.tar.gz

# delete a few (sometimes) problematic bundled libraries
rm -v /opt/pypy/lib/libtk*.so /opt/pypy/lib/libz.so*

ln -sv '/opt/pypy/bin/pypy' /usr/local/bin/

# smoke test
pypy --version

## this i shere, that non docker builds can keep the auto installed packages, e.g. the CI
if [ -n "$KEEP_AUTO_PACKAGES_INSTALLED" ]; then

    "$SUDO" apt-mark auto '.*' >/dev/null
    # shellcheck disable=SC2086
    [ -z "$savedAptMark" ] || "$SUDO" apt-mark manual $savedAptMark >/dev/null

    export shellPid="$$"

    set +o pipefail

    TO_MARK_MANUAL="$(find /opt/pypy -type f -executable -exec ldd '{}' ';' | awk '/=>/ { so = $(NF-1); if (index(so, "/usr/local/") == 1) { next }; gsub("^/(usr/)?", "", so); printf "*%s\n", so }' | grep -vE 'lib(tcl|tk|X[a-z]*)[0-9]*[.]' | awk '/not found/ { print >> "/dev/stderr"; system("kill -9 -$shellPid") } /=>/ { so = $(NF-1); if (index(so, "/usr/local/") == 1 || index(so, "/opt/pypy/") == 1) { next }; gsub("^/(usr/)?", "", so); printf "*%s\n", so }' | sort -u | sort -u | xargs -r dpkg-query --search | xargs -rt dpkg-query --search | cut -d: -f1 | # https://manpages.debian.org/bookworm/dpkg/dpkg-query.1.en.html#S (we ignore diversions and it'll be really unusual for more than one package to provide any given .so file)
        awk 'sub(":$", "", $1) { print $1 }' | sort -u | sort -u)"

    set -o pipefail

    # shellcheck disable=SC2086
    "$SUDO" apt-mark manual $TO_MARK_MANUAL >/dev/null

    "$SUDO" apt-get purge -y --auto-remove -o APT::AutoRemove::RecommendsImportant=false

fi
# smoke test again, to be sure
pypy --version

pypy -m ensurepip --default-pip

# smoke test
pip --version

# https://github.com/docker-library/python/issues/952
# https://github.com/docker-library/python/issues/1023
pip install --disable-pip-version-check --no-cache-dir --no-compile 'wheel<0.46'

find /opt/pypy -depth \
    \( \
    \( -type d -a \( -name test -o -name tests \) \) \
    -o \
    \( -type f -a \( -name '*.pyc' -o -name '*.pyo' \) \) \
    \) -exec rm -rf '{}' +
rm -f get-pip.py
