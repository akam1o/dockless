The decompressor of Zstandard 1.5.7 (https://github.com/facebook/zstd, release tarball
zstd-1.5.7.tar.gz, sha256 eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3),
unchanged: lib/zstd.h, lib/zstd_errors.h, lib/common (without pool and threading) and
lib/decompress (without the x86-64 assembly). include/ holds copies of the two public headers.
dockless reads zstd-compressed image layers with it (CDockless's sys/index.c). BSD-licensed: LICENSE.
