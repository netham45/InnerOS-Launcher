# Sourced by both the apt identity stage and the installation stage.
set -- build-essential bc \
    "clang-$LLVM_VERSION" "llvm-$LLVM_VERSION" "llvm-$LLVM_VERSION-dev" "lld-$LLVM_VERSION" \
    meson ninja-build cmake ccache python3 pkgconf git unzip e2fsprogs fakeroot bsdextrautils
