#!/bin/bash
set -e
URL=https://github.com/ouncebrew/kaihen/releases/download/20261201.1/libkaihen-20261201.1-1-any.pkg.tar.zst
SUM=6daf0e3d1930119f7e5d72a5de664e0fdee90d5267bc9feebcc47f8e41147552
B=build/plugin
rm -rf $B
mkdir -p $B
curl -fsSL -o $B/libkaihen.pkg.tar.zst $URL
echo "$SUM  $B/libkaihen.pkg.tar.zst" | shasum -a 256 -c -
cp -r plugin/Makefile plugin/source $B/
cp source/sigcmd.h $B/source/
docker run --rm -v "$PWD/$B:/work" -w /work ounce-devkit bash -c '
    set -e
    bsdtar -xf libkaihen.pkg.tar.zst -C / --exclude .PKGINFO --exclude .MTREE --exclude .BUILDINFO
    make'
cp $B/seedswap-sig.nso plugin/seedswap-sig.nso
shasum -a 256 plugin/seedswap-sig.nso
