#!/bin/bash
# On a Mac with Xcode, cmake, ninja and ccache, from the repository:
#   games/alice1/ios/build.sh own      compiles only the port's own code and the shell
#   games/alice1/ios/build.sh GENDIR   out/Alice1-test2.ipa; GENDIR holds the translated exe_*.cpp, fg_*.cpp, cg_*.cpp
# J: compile jobs (default 6; the build Mac has fallen over when saturated).
set -euo pipefail
cd "$(dirname "$0")/../../.."
own=OFF; gen=${1:?own or the folder of translated code}; [ "$gen" = own ] && own=ON && gen=
ipa=${IPA:-Alice1-test2.ipa}
cmake -S games/alice1 -B build-ios -G Ninja -DCMAKE_BUILD_TYPE=Release -DALICE1_GEN_DIR="$gen" -DALICE1_OWN_ONLY=$own \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 \
    -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_MACOSX_BUNDLE=OFF
if [ $own = ON ]; then nice ninja -C build-ios -j "${J:-2}" -k 0 alice1_own; exit; fi
time nice ninja -C build-ios -j "${J:-6}" alice1
rm -rf out; app=out/Payload/Alice.app; mkdir -p "$app"
cp build-ios/alice1 "$app/Alice"
cp games/alice1/ios/icons/*.png "$app/"
plutil -convert binary1 -o "$app/Info.plist" games/alice1/ios/Info.plist
printf 'APPL????' > "$app/PkgInfo"
strip -S "$app/Alice"                      # function names stay in for backtraces
codesign --remove-signature "$app/Alice" 2>/dev/null || true
xcrun vtool -show-build "$app/Alice"
otool -L "$app/Alice"
(cd out && zip -qry -9 "$ipa" Payload)
sync
ls -l "out/$ipa"; shasum -a 256 "out/$ipa"
