#!/bin/bash
# mongod 7.0.14 on the C library's malloc, for bench_app_contrast.py --mongod.
# The released binary bundles tcmalloc and defines malloc and mmap itself, so
# LD_PRELOAD cannot replace them.
#
# Tested on Amazon Linux 2023, aarch64 (14 minutes on 64 cores).
#   bash build_mongod_system.sh [OUTPUT]      (default ./mongod-system)
set -euo pipefail
OUT=$(realpath -m "${1:-mongod-system}"); V=7.0.14; W=${WORK:-$HOME/mongo-build}
sudo dnf -q -y install gcc gcc-c++ make git python3 python3-pip python3-devel openssl-devel libcurl-devel \
  xz-devel tar gzip which binutils lld libffi-devel
mkdir -p "$W/src"; cd "$W"
curl -fsSL "https://github.com/mongodb/mongo/archive/refs/tags/r$V.tar.gz" | tar xz -C src --strip-components=1
python3 -m venv venv; . venv/bin/activate; cd src
pip install -q -U pip 'setuptools<70' wheel 'cython<3'
pip install -q -r etc/pip/compile-requirements.txt
python buildscripts/scons.py MONGO_VERSION=$V --allocator=system --linker=lld --disable-warnings-as-errors \
  --release -j"$(nproc)" install-mongod
strip -o "$OUT" build/install/bin/mongod
nm -D "$OUT" | grep -q ' U malloc@' || { echo "mongod does not import malloc from libc" >&2; exit 1; }
ls -l "$OUT"
