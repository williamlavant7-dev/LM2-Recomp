# LM2 Recomp on Linux (x86-64)

Status: **experimental.** The Linux build is the Windows build's Vulkan renderer on the Linux host layer that LAS
Recomp ships on Linux. LM2 Recomp's own parts (the 32-bit game code, online play) are mostly tested on Windows; the
README's "Linux and macOS" section says what was checked. aarch64 builds compile but have not been run.

## Running the AppImage
    chmod +x LM2.Recomp-<version>-linux-x86_64.AppImage
    ./LM2.Recomp-<version>-linux-x86_64.AppImage

Needs: glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36, Arch, SteamOS, ...), a Vulkan 1.3 driver (Mesa
RADV / ANV / NVK, or NVIDIA's) and a CPU with SSE4.2 (faster with AVX2).

The first time, the start screen asks for the folder with your own extracted game files (`exefs/` and `romfs/`),
copies them into the data folder and builds the game code from them (once, with a progress bar).

Everything the app writes lives in `~/.local/share/lm2recomp` (`$XDG_DATA_HOME/lm2recomp`): game files
(`extracted/`), saves, settings, shader caches and mods (`mods/<name>/romfs/`). Started without a terminal the log is
`~/.local/share/lm2recomp/lm2recomp.log`; from a terminal it prints there instead. `LARECOMP_DATA_ROOT=<dir>` uses
another folder.

If the AppImage won't start with a FUSE error, install your distribution's `fuse3` package, or run it with
`APPIMAGE_EXTRACT_AND_RUN=1`. On a Steam Deck, put `APPIMAGE_EXTRACT_AND_RUN=1 %command%` in the launch options.

ScareScraper Local Play uses UDP port 41950 (up to 41957) on your network; allow it in your firewall if you have one.

## Building from source
Ubuntu / Debian packages (other distributions: the same libraries under their names). SDL3 must be 3.4 or newer; where
the distribution ships an older one, `tools/linux/build_deps.sh x86_64` builds the pinned SDL3, FFmpeg and shaderc into
`build/linux/x86_64/deps` (then pass `DEPS=$PWD/build/linux/x86_64/deps SHADERC=-lshaderc_shared` to make).

    sudo apt install clang lld make pkg-config python3-venv libsdl3-dev libavformat-dev libavcodec-dev \
        libavutil-dev libswscale-dev libvulkan-dev libshaderc-dev libvulkan-memory-allocator-dev glslc

The clang must be recent: the lifted FP code uses `__builtin_elementwise_*`, which clang 15 lacks (the AppImage
container uses clang 21). Then from the repo root:

    python3 -m venv tools/venv && tools/venv/bin/pip install lz4 capstone unicorn
    make gen GAME=<folder with exefs/ and romfs/>   # once: recompile the game code from your own game files
    make -j                                         # -> build/lm2recomp and the game code library build/lm2game.so

Run `./build/lm2recomp` from the repo root: with `extracted/` (your game files) in the starting folder it uses that
folder for everything (dev mode) instead of `~/.local/share/lm2recomp`.

## AppImage
Needs podman (`sudo apt install podman`).

    make appimage    # -> build/dist/LM2 Recomp-<version>-linux-x86_64.AppImage

Everything is built in an Ubuntu 22.04 container (`tools/linux/Containerfile`), so the result runs on glibc 2.35+:
SDL3, an LGPL-only FFmpeg and shaderc from pinned sources (`tools/linux/build_deps.sh`), the game code generator
frozen with PyInstaller (`tools/linux/gen_helper.sh`), then the app (`tools/linux/package.sh`). The AppImage holds
`lm2recomp`, `lm2gen/` (the generator), `zig/` (the compiler the start screen builds the game code with),
`gamelib-src/`, fonts and the bundled libraries. Not bundled: glibc, libstdc++, the Vulkan loader and GPU drivers.
No game files and no game code.

`make appimage ARCH=aarch64` cross-compiles the ARM version the same way (needs QEMU user emulation); untested.
`tools/linux/smoketest.sh` is LAS Recomp's release check and does not apply to LM2 yet.

## Differences from Windows
- Platform layer `runtime/platform/linux.c`: the guest window is one read/write mapping (`MAP_NORESERVE`), crashes are
  caught with `sigaction` on an alternate stack and logged with a backtrace.
- The HLE / service / reset tables are ELF sections found through the linker's `__start_` / `__stop_` symbols.
- Renderer: the Windows Vulkan backend unchanged.
- Game text without imported Switch fonts uses the bundled BIZ UDPGothic; menus use DejaVu Sans.
