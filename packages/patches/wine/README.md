# Wine 10.19 Minimal Patchset for A20OS

A20OS uses upstream Alpine 3.23 runtime libraries for all Wine dependencies
(`musl`, `gnutls`, `freetype`, `libx11`, `mesa`, `pulseaudio`, `faudio`,
`gstreamer`, `vulkan-loader`, `sdl2`). Wine itself is built via
`tools/packaging/build_wine.py` for two reasons:

1. **AArch64 ARM64EC + WoW64 support**: Alpine 3.23's `aarch64/wine` package is
   built only with `--enable-win64` (native ARM64 binaries only) and omits
   `--enable-archs=arm64ec,aarch64,i386`, which is required to load FEX-Emu PE
   DLLs (`libarm64ecfex.dll` / `libwow64fex.dll`) and run x86/x86_64 Windows
   applications and games.
2. **Upstream Wine 10.19 bugfixes** (below) not yet backported in Alpine 3.23's
   `wine-10.19-r0`:

| Patch | Scope | Reason |
| --- | --- | --- |
| `common/0001-alpine-rpath.patch` | musl | Alpine 3.23's own `$ORIGIN` rpath configure patch for musl unixlibs. |
| `common/0002-preloader-preserve-stack-tls.patch` | musl | Prevents `wine-preloader` from unmapping the active 8 MiB stack/TLS window. |
| `common/0003-fix-guard-page-stack-base-boundary.patch` | upstream bug | Fixes off-by-one `stack_info.end` boundary check on `VPROT_GUARD` faults in `dlls/ntdll/unix/virtual.c`. |
| `common/0004-conhost-dumb-tty-and-console-fallback.patch` | console | Restores standard handles when `conhost` attaches to a dumb/serial TTY. |
| `common/0005-egl-skip-hw-devices-when-force-software.patch` | fallback | Ensures `LIBGL_ALWAYS_SOFTWARE=1` skips hardware EGL devices when software fallback is selected. |
| `wow64/0001-wow64-fix-audio-is-format-supported-struct.patch` | upstream bug | Drops stale `PTR32 fmt_out` field in `pulse_wow64_is_format_supported` / `alsa_wow64_is_format_supported` (fixes 32-bit `%ebx` stack clobber crash in Win32 audio). |
| `wow64/0002-wow64-enforce-highest-user-address-on-alloc.patch` | upstream bug | Enforces `highest_user_address` on explicit-base `wow64_NtAllocateVirtualMemory[Ex]`. |
| `arm64ec/0001-winnt-crtdbg-arm64ec-clang.patch` | aarch64 / Clang | Guards remaining x86 inline asm & TSO atomic macros in `winnt.h`/`crtdbg.h` against `__arm64ec__` under newer `llvm-mingw` Clang. |
| `arm64ec/0002-wine-inf-fex-wow64-defaults.patch` | aarch64 / FEX | Registers `libarm64ecfex.dll` (`amd64`) and `libwow64fex.dll` (`x86`) in `[PreInstall.ntarm64]` so `wineboot --init` populates `C:\windows\syswow64\` on first boot. |
