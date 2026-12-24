#!/bin/zsh
# SPDX-License-Identifier: MIT
# Use an existing, patched hl Venus build and its Debian development sysroot.
# Stage outputs to a private directory, never to an installed application.
set -euo pipefail
umask 077
if (( $# < 3 || $# > 4 )); then
    print -u2 'usage: build.zsh VENUS_WORK ARM64_SYSROOT OUTPUT [--test | --shared | --readback]'
    exit 2
fi
if (( $# == 4 )) && [[ $4 != --test && $4 != --shared && $4 != --readback ]]; then
    print -u2 "unknown surface test: $4"
    exit 2
fi
B=$1 G=$2 O=$3
src=$(cd "$(dirname "$0")" && pwd)
cd "$src"
[[ "$B" = /* && "$G" = /* && -f "$B/build/build.ninja" && -d "$G/usr" && "$O" = /* && "$O" != /Applications/* ]]
mkdir "$O"
MV=/opt/homebrew/opt/molten-vk/libexec/include
K=${VULKAN_HEADERS:?set VULKAN_HEADERS to the Vulkan-Headers include directory}
cc=/opt/homebrew/opt/llvm/bin/clang
guestcc() { "$cc" --target=aarch64-linux-gnu --sysroot="$G" --gcc-toolchain="$G/usr" -fuse-ld=lld -I"$K" -Ihl -D_GNU_SOURCE -Wall -O2 "$@"; }
guestcc -shared -fPIC hl/layer.c hl/geometry.c -lxcb -pthread -o "$O/layer.so" -Wl,-z,defs
cp hl/layer.json "$O"
# The loader binds the application's original library at this guest path.
# Only the dependency name is needed for linking. Do not ship the stub.
guestcc -shared -nostdlib -x c /dev/null -Wl,-soname,/opt/hl-angle/libGLESv2.so -o "$O/angle-link.so"
guestcc -shared -fPIC hl/pack.c -Wl,-Bsymbolic-functions,-z,defs,--no-as-needed "$O/angle-link.so" -Wl,--as-needed -ldl -pthread -o "$O/pack.so"
native_flags=(-O2 -fobjc-arc -fblocks -Wno-deprecated-declarations -Wall -Wextra -Ihl)
clang $native_flags -I"$MV" -c hl/worker.m -o "$O/worker.o"
python3.14 -B - "$B/build" "$O" <<'PY'
import subprocess as sp,sys,shlex,pathlib
d=pathlib.Path(sys.argv[2])
args=shlex.split(sp.check_output(['ninja','-t','commands','vtest/virgl_test_server'],cwd=sys.argv[1],text=True).splitlines()[-1])
args[args.index('-o')+1]=str(d/'hl-gpu')
args[1:1]=[str(d/'worker.o'),'-framework','Metal','-framework','IOSurface','-framework','Foundation']
sp.run(args,cwd=sys.argv[1],check=True)
PY
codesign -s - -f "$O/hl-gpu"
if [[ "$#" = 4 && "$4" = --test ]]; then
    guestcc tests/scene.c -o "$O/scene" -lX11 -ldl
    native_flags+=(-DHL_TEST)
elif [[ "$#" = 4 && "$4" = --shared ]]; then
    guestcc tests/shared.c -o "$O/scene" -lX11
    native_flags+=(-DHL_FRAME_TEST)
elif [[ "$#" = 4 && "$4" = --readback ]]; then
    guestcc tests/readback.c -o "$O/scene" -lX11 -ldl
fi
clang $native_flags -dynamiclib xpra/display.m -Wl,-install_name,@rpath/libHLSurface.dylib \
    -framework Metal -framework IOSurface -framework AppKit -framework QuartzCore -lbsm -o "$O/display.dylib"
codesign -s - -f "$O/display.dylib"
