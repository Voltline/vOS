#!/bin/bash
# FILE: toolchain/build_sdl.sh
# Cross-compile SDL2 for vOS (VOS_ARCH) as a static library in the sysroot, with a vOS video driver
# (toolchain/sdl/SDL_vosfbvideo.c: /dev/fb0 and evdev input), plus SDL's testsprite2 and
# testdraw2 examples in <out>/sdl-examples.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
OUT_DIR="${VOS_OUT}/sdl-examples"
LINUX_HEADERS="${VOS_OUT}/linux-headers/include"
JOBS="${JOBS:-8}"

SDL_VER=2.32.10
SDL_SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
SDL_SRC="${THIRD_PARTY}/SDL2-${SDL_VER}"
SDL_BUILD="${THIRD_PARTY}/SDL2-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH

if [ ! -f "${SDL_SRC}.tar.gz" ]; then
    echo "==> Downloading SDL2 ${SDL_VER}"
    curl -fL "https://github.com/libsdl-org/SDL/releases/download/release-${SDL_VER}/SDL2-${SDL_VER}.tar.gz" \
        -o "${SDL_SRC}.tar.gz.part"
    mv "${SDL_SRC}.tar.gz.part" "${SDL_SRC}.tar.gz"
fi
echo "${SDL_SHA256}  ${SDL_SRC}.tar.gz" | shasum -a 256 -c - > /dev/null
[ -d "${SDL_SRC}" ] || tar -xzf "${SDL_SRC}.tar.gz" -C "${THIRD_PARTY}"

# The vOS driver, registered like SDL's own; and without udev, find input devices by scanning
# /dev/input, which SDL leaves as a TODO.
mkdir -p "${SDL_SRC}/src/video/vosfb"
cp "${ROOT_DIR}/toolchain/sdl/SDL_vosfbvideo.c" "${SDL_SRC}/src/video/vosfb/"
python3 - "${SDL_SRC}" <<'PY'
import sys
src = sys.argv[1]

def patch(path, old, new, marker):
    path = f"{src}/{path}"
    text = open(path).read()
    if marker in text:
        return
    assert old in text, (path, old)
    open(path, "w").write(text.replace(old, new, 1))

patch("CMakeLists.txt", "  if(SDL_OFFSCREEN)\n",
      "  if(SDL_VOSFB)\n"
      "    set(SDL_VIDEO_DRIVER_VOSFB 1)\n"
      "    file(GLOB VIDEO_VOSFB_SOURCES ${SDL2_SOURCE_DIR}/src/video/vosfb/*.c)\n"
      "    list(APPEND SOURCE_FILES ${VIDEO_VOSFB_SOURCES})\n"
      "    set(HAVE_SDL_VIDEO TRUE)\n"
      "  endif()\n"
      "  if(SDL_OFFSCREEN)\n", "SDL_VOSFB")
patch("include/SDL_config.h.cmake", "#cmakedefine SDL_VIDEO_DRIVER_OFFSCREEN",
      "#cmakedefine SDL_VIDEO_DRIVER_VOSFB @SDL_VIDEO_DRIVER_VOSFB@\n#cmakedefine SDL_VIDEO_DRIVER_OFFSCREEN",
      "SDL_VIDEO_DRIVER_VOSFB")
patch("src/video/SDL_sysvideo.h", "extern VideoBootStrap DUMMY_bootstrap;",
      "extern VideoBootStrap VOSFB_bootstrap;\nextern VideoBootStrap DUMMY_bootstrap;", "VOSFB_bootstrap")
patch("src/video/SDL_video.c", "#ifdef SDL_VIDEO_DRIVER_OFFSCREEN\n    &OFFSCREEN_bootstrap,",
      "#ifdef SDL_VIDEO_DRIVER_VOSFB\n    &VOSFB_bootstrap,\n#endif\n"
      "#ifdef SDL_VIDEO_DRIVER_OFFSCREEN\n    &OFFSCREEN_bootstrap,", "VOSFB_bootstrap")
patch("src/core/linux/SDL_evdev.c", "                /* TODO: Scan the devices manually, like a caveman */\n",
      """                /* vOS: no udev, so look at each event device's capabilities */
                int i;
                for (i = 0; i < 32; i++) {
                    char path[32];
                    unsigned long ev[NBITS(EV_MAX)] = { 0 }, abs[NBITS(ABS_MAX)] = { 0 };
                    unsigned long key[NBITS(KEY_MAX)] = { 0 }, rel[NBITS(REL_MAX)] = { 0 };
                    int fd, cls;
                    SDL_snprintf(path, sizeof(path), "/dev/input/event%d", i);
                    fd = open(path, O_RDONLY | O_CLOEXEC);
                    if (fd < 0) {
                        continue;
                    }
                    ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev);
                    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
                    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
                    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel);
                    close(fd);
                    cls = SDL_EVDEV_GuessDeviceClass(ev, abs, key, rel);
                    if (cls) {
                        SDL_EVDEV_device_added(path, cls);
                    }
                }
""", "vOS: no udev")
PY

# ===== The library =====
OFF=(X11 WAYLAND KMSDRM OPENGL OPENGLES VULKAN RPI VIVANTE DIRECTFB OFFSCREEN LIBUDEV DBUS IBUS HIDAPI
     ALSA JACK ESD PIPEWIRE PULSEAUDIO ARTS NAS SNDIO OSS LIBSAMPLERATE RPATH SHARED TESTS)
CMAKE_OFF=()
for o in "${OFF[@]}"; do
    CMAKE_OFF+=("-DSDL_${o}=OFF")
done
if [ ! -f "${SDL_BUILD}/build.ninja" ]; then
    cmake -S "${SDL_SRC}" -B "${SDL_BUILD}" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DCMAKE_C_FLAGS="-D__EXPORTED_HEADERS__ -idirafter ${LINUX_HEADERS}" \
        -DSDL_STATIC=ON -DSDL_TEST=ON -DSDL_VOSFB=ON -DSDL_DUMMYVIDEO=ON \
        "${CMAKE_OFF[@]}" > "${SDL_BUILD}.log" 2>&1 || { tail -40 "${SDL_BUILD}.log"; exit 1; }
fi
ninja -C "${SDL_BUILD}" -j "${JOBS}" > "${SDL_BUILD}.log" 2>&1 || { tail -40 "${SDL_BUILD}.log"; exit 1; }
ninja -C "${SDL_BUILD}" install > /dev/null
grep -q 'define SDL_VIDEO_DRIVER_VOSFB 1' "${SYSROOT_USR}/include/SDL2/SDL_config.h"
grep -q 'define SDL_INPUT_LINUXEV 1' "${SYSROOT_USR}/include/SDL2/SDL_config.h"

# ===== Examples =====
# testsprite2 loads icon.bmp from the directory of its executable (SDL_GetBasePath()).
mkdir -p "${OUT_DIR}"
for t in testsprite2 testdraw2; do
    "${VOS_CC}" -std=gnu11 -O2 -I"${SYSROOT_USR}/include/SDL2" -D_REENTRANT \
        "${SDL_SRC}/test/${t}.c" "${SDL_SRC}/test/testutils.c" \
        -L"${SYSROOT_USR}/lib" -lSDL2_test -lSDL2 -lm -o "${OUT_DIR}/${t}"
done
cp "${SDL_SRC}/test/icon.bmp" "${OUT_DIR}/icon.bmp"
echo "==> SDL2 ${SDL_VER} in ${SYSROOT_USR}, examples in ${OUT_DIR}"
