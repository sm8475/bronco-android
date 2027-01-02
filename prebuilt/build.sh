#!/bin/bash
# Build the parts that Android's own build system has no rules for: the Vulkan driver (Mesa),
# the camera library (libcamera) and the graph of the audio processor (topology).
# Run it in the top folder of the Android tree, after "breakfast bronco" and "m libcrypto.vendor libexif.vendor libjpeg.vendor libyuv.vendor".
# Needs Meson, Ninja, pkg-config, m4, alsatplg (alsa-utils) and ANDROID_NDK (r28 or newer).
set -euo pipefail
top=$PWD
here=$(cd "$(dirname "$0")" && pwd)
work=${OUT_DIR:-$top/out}/bronco-prebuilt
out=$here/out
ndk=${ANDROID_NDK:?set ANDROID_NDK}/toolchains/llvm/prebuilt/linux-x86_64
libs=${ANDROID_PRODUCT_OUT:?run breakfast bronco first}/vendor/lib64
mesa=26.3.2
mesa_sum=a517285df253e605b5f5cb3ed600c2b2d44540e32ce46aa118d244bec89b103d
libcamera=v0.8.0
topology=b94d118dff5f334b8633338268ccf148a482b1d2
mkdir -p "$work" "$out"

# cross_file NAME PKGCONFIG_DIR [C++ FLAG...]
cross_file() {
	local name=$1 pc=$2 flags=
	shift 2
	for f in "$@"; do flags+=", '$f'"; done
	cat > "$work/$name.ini" <<-EOF
	[binaries]
	ar = '$ndk/bin/llvm-ar'
	c = '$ndk/bin/aarch64-linux-android35-clang'
	cpp = ['$ndk/bin/aarch64-linux-android35-clang++'$flags]
	strip = '$ndk/bin/llvm-strip'
	pkg-config = ['env', 'PKG_CONFIG_LIBDIR=$pc', '$(command -v pkg-config)']
	[host_machine]
	system = 'android'
	cpu_family = 'aarch64'
	cpu = 'armv8'
	endian = 'little'
	EOF
}

build_mesa() {
	local src=$work/mesa-$mesa
	if [ ! -d "$src" ]; then
		curl -fsSL --retry 3 -o "$work/mesa.tar.xz" "https://archive.mesa3d.org/mesa-$mesa.tar.xz"
		echo "$mesa_sum  $work/mesa.tar.xz" | sha256sum -c --quiet
		tar -C "$work" -xf "$work/mesa.tar.xz"
	fi
	cross_file mesa "$work/none" -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
	rm -rf "$work/mesa"
	meson setup "$work/mesa" "$src" --cross-file "$work/mesa.ini" -Dcpp_link_args=-static-libstdc++ \
		-Dbuildtype=release -Dstrip=true -Dplatforms=android -Dplatform-sdk-version=35 \
		-Dandroid-stub=true -Dandroid-libbacktrace=disabled -Dgallium-drivers= \
		-Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm -Degl=disabled -Dgbm=disabled \
		-Dglx=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
		-Dzstd=disabled
	ninja -C "$work/mesa" src/freedreno/vulkan/libvulkan_freedreno.so
	"$ndk/bin/llvm-strip" -o "$out/vulkan.freedreno.so" "$work/mesa/src/freedreno/vulkan/libvulkan_freedreno.so"
}

# The camera library links with Android's own libraries. Only their headers and names matter here.
camera_libraries() {
	local sys=$work/sys pc=$work/sys/pkgconfig
	rm -rf "$sys"; mkdir -p "$sys/include" "$pc"
	cp "$libs"/lib{crypto,exif,jpeg,yuv}.so "$sys"
	cp -r external/libyuv/include/. external/libexif/libexif external/boringssl/src/include/openssl "$sys/include"
	cp external/libjpeg-turbo/*.h external/libyaml/include/yaml.h "$sys/include"
	local o
	for f in external/libyaml/src/*.c; do
		o=$sys/$(basename "$f" .c).o
		"$ndk/bin/aarch64-linux-android35-clang" -O2 -fPIC -Iexternal/libyaml/include \
			-DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 -DYAML_VERSION_PATCH=5 \
			'-DYAML_VERSION_STRING="0.2.5"' -c "$f" -o "$o"
	done
	"$ndk/bin/llvm-ar" rcs "$sys/libyaml.a" "$sys"/*.o
	local name lib version
	while read -r name lib version; do
		printf 'Name: %s\nDescription: %s\nVersion: %s\nLibs: -L%s -l%s\nCflags: -I%s/include\n' \
			"$name" "$name" "$version" "$sys" "$lib" "$sys" > "$pc/$name.pc"
	done <<-EOF
	egl EGL 1.5
	glesv2 GLESv2 1.5
	libcrypto crypto 3.0
	libexif exif 0.6.24
	libjpeg jpeg 3.0
	libyuv yuv 1900
	yaml-0.1 yaml 0.2.5
	EOF
}

build_libcamera() {
	local src=$work/libcamera
	rm -rf "$src"
	git clone -q --depth 1 -b $libcamera "${LIBCAMERA_SOURCE:-https://git.libcamera.org/libcamera/libcamera.git}" "$src"
	git -C "$src" apply "$here"/libcamera/*.patch
	camera_libraries
	cross_file libcamera "$work/sys/pkgconfig"
	rm -rf "$work/camera"
	meson setup "$work/camera" "$src" --cross-file "$work/libcamera.ini" --wrap-mode=nofallback \
		-Dc_args="-I$work/sys/include" -Dcpp_args="-I$work/sys/include" \
		-Dbuildtype=release -Dprefix=/vendor -Dsysconfdir=/vendor/etc -Dlibdir=lib64 \
		-Dandroid=enabled -Dandroid_platform=minigbm -Dpipelines=simple -Dipas=softisp \
		-Dsoftisp-gpu=enabled -Dcam=disabled -Dgstreamer=disabled -Ddocumentation=disabled \
		-Dqcam=disabled -Dlc-compliance=disabled -Dpycamera=disabled -Dtracing=disabled \
		-Dudev=disabled -Dv4l2=disabled -Dlibdw=disabled -Dlibunwind=disabled -Dwerror=false
	ninja -C "$work/camera"
	# The image processing module is signed as built, so nothing here is stripped.
	cp -L "$work"/camera/src/libcamera/libcamera.so "$work"/camera/src/libcamera/base/libcamera-base.so \
		"$work"/camera/src/android/libcamera-hal.so "$work"/camera/src/ipa/softisp/ipa_softisp.so{,.sign} \
		"$ndk/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$out"
}

# White balance, colour and lens shading come from the stock tuning files (proprietary/).
camera_tuning() {
	python3 -I "$here/libcamera/tuning.py" "$here/../proprietary/files" "$out"
}

# The tuning of the speaker protection and the graphs of phone calls come from the
# stock calibration (proprietary/).
build_topology() {
	local src=$work/topology acdb=$here/../proprietary/files/MTP_acdb_cal.acdb
	local ar=$top/hardware/qcom-caf/sm8450/audio/graphservices
	[ -d "$src" ] || git clone -q https://github.com/Srinivas-Kandagatla/audioreach-topology.git "$src"
	git -C "$src" checkout -q $topology
	cc -O1 -w -Wno-incompatible-pointer-types "-D__unused=__attribute__((unused))" \
		-I"$ar/acdb/inc" -I"$ar/acdb/api" -I"$ar/ar_osal/api" -o "$work/acdb-graph" \
		"$here/../audio/topology/acdb-graph.c" "$ar"/acdb/src/*.c \
		"$ar"/ar_osal/src/linux/ar_osal_{file_io,heap,mem_op,mutex,string}.c
	mkdir -p "$work"/voice-{rx,tx}
	# Call to the earpiece, and from one microphone with the echo canceller
	"$work/acdb-graph" "$acdb" "$work/voice-rx" a1000000=a1000010 a2000000=a2000004 \
		ac000000=ac000005 af000000=af000001 b3000000=b3000001
	"$work/acdb-graph" "$acdb" "$work/voice-tx" a3000000=a3000004 ad000000=ad000008 \
		b1000000=b1000007 b3000000=b3000001
	# alsatplg names widgets that only the sound card itself has. That is normal.
	python3 "$here/../audio/topology/build.py" "$src" "$acdb" \
		"$work"/voice-{rx,tx} "$out/motorola-bronco-tplg.bin" 2> "$work/topology.log" || { cat "$work/topology.log"; return 1; }
}

for part in ${*:-mesa libcamera topology}; do
	case $part in
	mesa) build_mesa ;;
	libcamera) build_libcamera; camera_tuning ;;
	topology) build_topology ;;
	*) echo "unknown part $part" >&2; exit 1 ;;
	esac
done
ls -l "$out"
