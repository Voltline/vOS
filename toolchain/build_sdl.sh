#!/bin/bash
# FILE: toolchain/build_sdl.sh
# Cross-compile SDL2 for vOS (VOS_ARCH) as a static library in the sysroot, with two vOS video
# drivers, plus SDL's testsprite2 and testdraw2 examples in <out>/sdl-examples:
# - vosdisplay (toolchain/sdl/SDL_vosdisplayvideo.c): windows on the window server, through
#   libvosdisplay. SDL tries it first. libSDL2.a carries the client library's connection code
#   (vos_display.o), so programs still link with -lSDL2 alone.
# - vosfb (toolchain/sdl/SDL_vosfbvideo.c): the whole /dev/fb0 and evdev input, when no window
#   server runs.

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
    curl -fL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/libsdl-org/SDL/releases/download/release-${SDL_VER}/SDL2-${SDL_VER}.tar.gz" \
        -o "${SDL_SRC}.tar.gz.part"
    mv "${SDL_SRC}.tar.gz.part" "${SDL_SRC}.tar.gz"
fi
echo "${SDL_SHA256}  ${SDL_SRC}.tar.gz" | shasum -a 256 -c - > /dev/null
[ -d "${SDL_SRC}" ] || tar -xzf "${SDL_SRC}.tar.gz" -C "${THIRD_PARTY}"

# The vOS driver, registered like SDL's own; and without udev, find input devices by scanning
# /dev/input, which SDL leaves as a TODO.
mkdir -p "${SDL_SRC}/src/video/vosfb" "${SDL_SRC}/src/video/vosdisplay" "${SDL_SRC}/src/audio/vosdsp"
cp "${ROOT_DIR}/toolchain/sdl/SDL_vosfbvideo.c" "${SDL_SRC}/src/video/vosfb/"
cp "${ROOT_DIR}/toolchain/sdl/SDL_vosdisplayvideo.c" "${SDL_SRC}/src/video/vosdisplay/"
cp "${ROOT_DIR}/toolchain/sdl/SDL_vosdspaudio.c" "${SDL_SRC}/src/audio/vosdsp/"
cat > "${SDL_SRC}/src/audio/vosdsp/SDL_vosdspaudio.h" <<'HDR'
#ifndef SDL_vosdspaudio_h_
#define SDL_vosdspaudio_h_
#include "../SDL_sysaudio.h"
#define _THIS SDL_AudioDevice *this
#endif
HDR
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
# The window server driver, tried before vosfb
patch("CMakeLists.txt", "  if(SDL_VOSFB)\n",
      "  if(SDL_VOSDISPLAY)\n"
      "    set(SDL_VIDEO_DRIVER_VOSDISPLAY 1)\n"
      "    file(GLOB VIDEO_VOSDISPLAY_SOURCES ${SDL2_SOURCE_DIR}/src/video/vosdisplay/*.c)\n"
      "    list(APPEND SOURCE_FILES ${VIDEO_VOSDISPLAY_SOURCES})\n"
      "    list(APPEND EXTRA_LIBS vosdisplay)\n"
      "    set(HAVE_SDL_VIDEO TRUE)\n"
      "  endif()\n"
      "  if(SDL_VOSFB)\n", "SDL_VOSDISPLAY")
patch("include/SDL_config.h.cmake", "#cmakedefine SDL_VIDEO_DRIVER_VOSFB",
      "#cmakedefine SDL_VIDEO_DRIVER_VOSDISPLAY @SDL_VIDEO_DRIVER_VOSDISPLAY@\n#cmakedefine SDL_VIDEO_DRIVER_VOSFB",
      "SDL_VIDEO_DRIVER_VOSDISPLAY")
patch("src/video/SDL_sysvideo.h", "extern VideoBootStrap VOSFB_bootstrap;",
      "extern VideoBootStrap VOSDISPLAY_bootstrap;\nextern VideoBootStrap VOSFB_bootstrap;", "VOSDISPLAY_bootstrap")
patch("src/video/SDL_video.c", "#ifdef SDL_VIDEO_DRIVER_VOSFB\n    &VOSFB_bootstrap,",
      "#ifdef SDL_VIDEO_DRIVER_VOSDISPLAY\n    &VOSDISPLAY_bootstrap,\n#endif\n"
      "#ifdef SDL_VIDEO_DRIVER_VOSFB\n    &VOSFB_bootstrap,", "VOSDISPLAY_bootstrap")
# The vOS /dev/dsp audio driver, tried before disk and dummy audio
patch("CMakeLists.txt", "  if(SDL_DUMMYAUDIO)\n",
      "  if(SDL_VOSDSP)\n"
      "    set(SDL_AUDIO_DRIVER_VOSDSP 1)\n"
      "    file(GLOB VOSDSP_SOURCES ${SDL2_SOURCE_DIR}/src/audio/vosdsp/*.c)\n"
      "    list(APPEND SOURCE_FILES ${VOSDSP_SOURCES})\n"
      "    set(HAVE_SDL_AUDIO TRUE)\n"
      "  endif()\n"
      "  if(SDL_DUMMYAUDIO)\n", "SDL_VOSDSP")
patch("include/SDL_config.h.cmake", "#cmakedefine SDL_AUDIO_DRIVER_DUMMY",
      "#cmakedefine SDL_AUDIO_DRIVER_VOSDSP @SDL_AUDIO_DRIVER_VOSDSP@\n#cmakedefine SDL_AUDIO_DRIVER_DUMMY",
      "SDL_AUDIO_DRIVER_VOSDSP")
patch("src/audio/SDL_sysaudio.h", "extern AudioBootStrap DISKAUDIO_bootstrap;",
      "extern AudioBootStrap VOSDSP_bootstrap;\nextern AudioBootStrap DISKAUDIO_bootstrap;", "VOSDSP_bootstrap")
patch("src/audio/SDL_audio.c", "#ifdef SDL_AUDIO_DRIVER_DISK\n    &DISKAUDIO_bootstrap,",
      "#ifdef SDL_AUDIO_DRIVER_VOSDSP\n    &VOSDSP_bootstrap,\n#endif\n"
      "#ifdef SDL_AUDIO_DRIVER_DISK\n    &DISKAUDIO_bootstrap,", "VOSDSP_bootstrap")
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
# Configure again when the cache predates the window server or audio driver
if [ ! -f "${SDL_BUILD}/build.ninja" ] || ! grep -q '^SDL_VOSDISPLAY:' "${SDL_BUILD}/CMakeCache.txt" \
        || ! grep -q '^SDL_VOSDSP:' "${SDL_BUILD}/CMakeCache.txt"; then
    cmake -S "${SDL_SRC}" -B "${SDL_BUILD}" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DCMAKE_C_FLAGS="-D__EXPORTED_HEADERS__ -idirafter ${LINUX_HEADERS}" \
        -DSDL_STATIC=ON -DSDL_TEST=ON -DSDL_VOSDISPLAY=ON -DSDL_VOSFB=ON -DSDL_VOSDSP=ON -DSDL_DUMMYVIDEO=ON \
        "${CMAKE_OFF[@]}" > "${SDL_BUILD}.log" 2>&1 || { tail -40 "${SDL_BUILD}.log"; exit 1; }
fi
ninja -C "${SDL_BUILD}" -j "${JOBS}" > "${SDL_BUILD}.log" 2>&1 || { tail -40 "${SDL_BUILD}.log"; exit 1; }
ninja -C "${SDL_BUILD}" install > /dev/null
# The window server driver calls libvosdisplay: put its connection code into libSDL2.a, so that
# -lSDL2 alone still links (an object is only pulled in once, so -lvosdisplay as well is fine)
# The same archiver that made libvosdisplay.a: its member names are GNU style, which the BSD ar
# that macOS has cannot read
AR_TOOL="${LLVM_AR:-$(command -v llvm-ar || echo ar)}"
CLIENT_DIR="${SDL_BUILD}/vosdisplay-client"
mkdir -p "${CLIENT_DIR}"
(cd "${CLIENT_DIR}" && "${AR_TOOL}" x "${SYSROOT_USR}/lib/libvosdisplay.a" vos_display.o)
cp "${CLIENT_DIR}/vos_display.o" "${CLIENT_DIR}/SDL_vosdisplay_client.o"
"${AR_TOOL}" rs "${SYSROOT_USR}/lib/libSDL2.a" "${CLIENT_DIR}/SDL_vosdisplay_client.o"
grep -q 'define SDL_VIDEO_DRIVER_VOSFB 1' "${SYSROOT_USR}/include/SDL2/SDL_config.h"
grep -q 'define SDL_VIDEO_DRIVER_VOSDISPLAY 1' "${SYSROOT_USR}/include/SDL2/SDL_config.h"
grep -q 'define SDL_AUDIO_DRIVER_VOSDSP 1' "${SYSROOT_USR}/include/SDL2/SDL_config.h"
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
