# vOS's changes to musl

`toolchain/build_musl.sh` applies these patches, in name order, to the musl release named by
`VOS_MUSL_VERSION` in `toolchain/arch.sh`. Each patch starts with a description of what it
changes and why. Most bring musl in line with POSIX.1-2024 where the musl libc-test suite or the
Open POSIX Test Suite found a difference.

The build records the version, the C flags and each patch's checksum. When any of them changes,
`build_musl.sh` extracts a fresh source tree and `build_musl.sh` and `build_shared_libs.sh` build
from scratch, because musl's own makefile does not track header changes.

A new patch is made against the tree with all earlier patches applied, so that the series
applies in order.
