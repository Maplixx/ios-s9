#!/bin/bash
# Build Mesa 25.0.7 (softpipe,freedreno + OSMesa + hakios-drm -> SweetGPU) for S9 iOS 16 arm64.
set -euo pipefail

VERSION=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
MDIR=$ROOT/s9/mesa
WORK=${MESA_WORK_DIR:-$ROOT/work/mesa}
OUT=$MDIR/out
DRIVERS=${DRIVERS:-softpipe,freedreno}
BUILD=build-${DRIVERS//,/-}

mkdir -p "$WORK" "$OUT"
cd "$WORK"

PATCHES=$(cat "$MDIR"/patches/*.patch | shasum -a 256 | awk '{print $1}')
if [ ! -d "mesa-$VERSION" ] || [ "$(cat "mesa-$VERSION/.s9-patches" 2>/dev/null || true)" != "$PATCHES" ]; then
	if [ ! -f "mesa-$VERSION.tar.xz" ]; then
		echo "Downloading mesa-$VERSION.tar.xz..."
		curl -sSL --fail -o "mesa-$VERSION.tar.xz" "https://archive.mesa3d.org/mesa-$VERSION.tar.xz"
	fi
	echo "$SHA256  mesa-$VERSION.tar.xz" | shasum -a 256 -c -
	rm -rf "mesa-$VERSION" build-*
	tar xJf "mesa-$VERSION.tar.xz"
	for p in "$MDIR"/patches/*.patch; do
		echo "Applying $(basename "$p")..."
		patch -s --no-backup-if-mismatch -d "mesa-$VERSION" -p1 < "$p"
	done
	echo "$PATCHES" > "mesa-$VERSION/.s9-patches"
fi

rm -rf "mesa-$VERSION/src/hakios-drm"
cp -r "$MDIR/hakios-drm" "mesa-$VERSION/src/hakios-drm"

if [ ! -x venv/bin/python3 ]; then
	python3 -m venv venv
	venv/bin/pip -q install mako pyyaml packaging
fi
export PATH="$WORK/venv/bin:$PATH"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CC_BIN=$(xcrun --sdk iphoneos --find clang)
CXX_BIN=$(xcrun --sdk iphoneos --find clang++)
AR_BIN=$(xcrun --sdk iphoneos --find ar)
RANLIB_BIN=$(xcrun --sdk iphoneos --find ranlib)
STRIP_BIN=$(xcrun --sdk iphoneos --find strip)
NM_BIN=$(xcrun --sdk iphoneos --find nm)
INSTALL_NAME_TOOL_BIN=$(xcrun --sdk iphoneos --find install_name_tool)

# Wrap compiler calls with target flags so meson detects an Apple arm64 iOS cross-toolchain cleanly.
mkdir -p "$WORK/bin"
cat > "$WORK/bin/s9-cc" <<EOF
#!/bin/sh
exec "$CC_BIN" -arch arm64 -miphoneos-version-min=16.0 -isysroot "$SDK" "\$@"
EOF
cat > "$WORK/bin/s9-cxx" <<EOF
#!/bin/sh
exec "$CXX_BIN" -arch arm64 -miphoneos-version-min=16.0 -isysroot "$SDK" "\$@"
EOF
chmod +x "$WORK/bin/s9-cc" "$WORK/bin/s9-cxx"

cat > cross.ini <<INI
[binaries]
c = ['$WORK/bin/s9-cc']
cpp = ['$WORK/bin/s9-cxx']
objc = ['$WORK/bin/s9-cc']
ar = '$AR_BIN'
ranlib = '$RANLIB_BIN'
strip = '$STRIP_BIN'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

if [ ! -f "$BUILD/build.ninja" ]; then
	meson setup "$BUILD" "mesa-$VERSION" --cross-file cross.ini --wrap-mode=nofallback \
		--prefix=/usr/local --libdir=lib --buildtype=release -Db_ndebug=true \
		-Dplatforms= -Dgallium-drivers="$DRIVERS" -Dfreedreno-kmds=msm -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dosmesa=true -Dllvm=disabled \
		-Dshared-glapi=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
		-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
		-Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= \
		-Dtools= -Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled \
		-Dlmsensors=disabled -Dbuild-tests=false
fi

ninja -C "$BUILD"

ls -la "$BUILD/src/gallium/targets/osmesa/"
otool -L "$BUILD/src/gallium/targets/osmesa/libOSMesa.8.dylib"

"$STRIP_BIN" -x -o "$OUT/libOSMesa.8.dylib" "$BUILD/src/gallium/targets/osmesa/libOSMesa.8.dylib"
"$INSTALL_NAME_TOOL_BIN" -id /usr/local/lib/libOSMesa.8.dylib "$OUT/libOSMesa.8.dylib"
codesign -f -s - "$OUT/libOSMesa.8.dylib"
codesign -dv "$OUT/libOSMesa.8.dylib"

"$NM_BIN" -gU "$OUT/libOSMesa.8.dylib" | awk '$3 ~ /^_gl/ { print substr($3, 2) }' > "$OUT/exported-gl.txt"
cp "mesa-$VERSION/src/mapi/glapi/registry/gl.xml" "$OUT/gl.xml"
(cd "$OUT" && shasum -a 256 libOSMesa.8.dylib exported-gl.txt gl.xml > SHA256SUMS)

echo "Built libOSMesa.8.dylib ($(wc -c < "$OUT/libOSMesa.8.dylib") bytes, $(wc -l < "$OUT/exported-gl.txt") gl* symbols)"

