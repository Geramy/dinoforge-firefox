# DinoForge Firefox (`dinoforge-firefox`)

Native Mozilla Firefox platform rewrite for **DinoForgeOS** — replacing GTK3, X11, Wayland, OpenGL, EGL, Vulkan, and PulseAudio with direct bindings to DinoForgeOS's **2D Window Handle (`DfWindowHandle`)**, **Loom GPU Shader Compiler (`loomc` / `webrender-loom`)**, and **`audio-universal`** PCM ring buffers.

---

## Architecture

```mermaid
flowchart TD
    Gecko["Mozilla Gecko + SpiderMonkey (W^X JIT)"]
    WR["WebRender Display List + Tiled Rasterizer"]
    WRLoom["webrender-loom (.loom -> .lbin multi-ISA compiler)"]
    Widget["widget/dinoforge (nsDinoforgeWidget + nsDinoforgeAppShell)"]
    Cubeb["media/cubeb_dinoforge (WebAudio / Video PCM)"]

    Shell["DinoForgeOS Liquid Glass Shell (loom-ui + DfWindowHandle)"]
    Epoll["libdino (df_epoll_wait + df_eventfd + df_socketpair)"]
    GPU["Loom GPU Drivers (RDNA 3.5 / Apple M5 AGX / Adreno 810-830 / Maxwell GM20B)"]
    Audio["DinoForgeOS audio-universal (HDA / ACP / MCA / LPASS / Tegra)"]

    Gecko --> WR
    Gecko --> Widget
    Gecko --> Cubeb
    WR --> WRLoom
    WRLoom --> GPU
    WRLoom --> Widget
    Widget --> Shell
    Widget --> Epoll
    Cubeb --> Audio
```

---

## Repository Layout

| Path | Role |
| :--- | :--- |
| `webrender-loom/` | Rust `#![no_std]`-compatible crate + C ABI staticlib compiling 5 real WebRender `.loom` shaders (`brush_solid`, `brush_image`, `brush_linear_gradient`, `cs_blur`, `composite_tile`) into CRC32C-verified `.lbin` binaries + tiled BGRA8 rasterizer with anti-aliased rounded corners & dirty-rect tracking. |
| `widget/dinoforge/` | C++20 Gecko platform widget (`nsDinoforgeWidget.{h,cpp}`) bound directly to `DfWindowHandle` + epoll/eventfd event loop (`nsDinoforgeAppShell.{h,cpp}`) supporting mouse, touch, Swype, keyboard, and OSK keyboard avoidance. |
| `media/cubeb_dinoforge/` | Native `cubeb` audio stream backend (`cubeb_dinoforge.{h,cpp}`) pumping `f32`/`s16le` stereo/mono PCM directly into `audio-universal` ring buffers. |
| `patches/` | Upstream `mozilla-central` integration patches (`0001`–`0004`) adding `*-unknown-dinoforge`, `--enable-default-toolkit=dinoforge-loom`, `webrender-loom`, and `cubeb_dinoforge`. |
| `scripts/apply-to-mozilla-central.sh` | Overlays all DinoForgeOS platform backends, custom Rust target specs, `mozconfig`, and patches onto an upstream `mozilla-central` checkout. |
| `targets/` & `mozconfig.dinoforge-*` | Custom LLVM/Rust target specifications (`x86_64-unknown-dinoforge`, `aarch64-unknown-dinoforge`) and cross-build configs. |

---

## Supported Loom GPU Targets

| Target ISA | Silicon | Binary Format |
| :--- | :--- | :--- |
| `gfx1151` | AMD Radeon 8060S RDNA 3.5 (Ryzen AI Max+ PRO 395) | `LBIN` + GFX11 ISA / `LOOM` v1 |
| `apple-m5-max-gpu` | Apple M5 Max AGX GPU | `LBIN` + `AM5G` CDM + USC bytecode |
| `adreno_810` | Qualcomm Adreno 810 (Snapdragon 7s Gen 3) | `LBIN` + `A810` IR3 code object |
| `adreno_830` | Qualcomm Adreno 830 (Snapdragon 8 Elite) | `LBIN` + `A830` IR3 code object |
| `gm20b` | NVIDIA Tegra X1 Maxwell `sm_53` (Switch 1) | `LBIN` + `GM20` QMD + SASS bundles |
| `cpu-tile` | Portable software tile fallback | `LBIN` + `CPUT` |

---

## Building & Running Tests

### 1. Standalone (`Geramy/dinoforge-firefox`)
```bash
# Rust WebRender-on-Loom shader compiler & tiled BGRA8 pipeline tests
RUSTFLAGS="-D warnings" cargo test --manifest-path webrender-loom/Cargo.toml

# Build C ABI staticlib + run C++20 widget/AppShell/cubeb/FFI test suite
RUSTFLAGS="-D warnings" cargo build --manifest-path webrender-loom/Cargo.toml
clang -Wall -Wextra -Werror -DDF_STANDALONE_SHIM -c tests/standalone_libdino_stub.c -o /tmp/df_stub.o
clang++ -std=c++20 -Wall -Wextra -Werror -DDF_STANDALONE_SHIM -DDF_LINK_WEBRENDER_LOOM \
  -Iwidget/dinoforge -Imedia/cubeb_dinoforge -Iwebrender-loom/include \
  widget/dinoforge/nsDinoforgeWidget.cpp \
  widget/dinoforge/nsDinoforgeAppShell.cpp \
  media/cubeb_dinoforge/cubeb_dinoforge.cpp \
  tests/test_firefox_port.cpp /tmp/df_stub.o \
  webrender-loom/target/debug/libwebrender_loom.a \
  -lpthread -ldl -lm -o /tmp/test_firefox_port && /tmp/test_firefox_port
```

### 2. Inside `DinoForgeOS` (with live `runtime-loom-compiler` + `libdino`)
```bash
# Verify byte-exact compilation through runtime/loom-compiler (LOOM v1 headers + CRC32C)
RUSTFLAGS="-D warnings" cargo test --manifest-path ports/firefox/webrender-loom/Cargo.toml --features with-loom-compiler

# Link against real libdino (`firefox_posix.c` + `window_client.c`) + webrender-loom staticlib
RUSTFLAGS="-D warnings" cargo build --manifest-path ports/firefox/webrender-loom/Cargo.toml --features with-loom-compiler
clang -Wall -Wextra -Werror -DDF_HOST_TEST -Iruntime/sdk/libdino/include -c runtime/sdk/libdino/src/firefox_posix.c -o /tmp/firefox_posix.o
clang -Wall -Wextra -Werror -DDF_HOST_TEST -Iruntime/sdk/libdino/include -c runtime/sdk/libdino/src/window_client.c -o /tmp/window_client.o
clang++ -std=c++20 -Wall -Wextra -Werror -DDF_HOST_TEST -DDF_LINK_WEBRENDER_LOOM \
  -Iruntime/sdk/libdino/include -Iports/firefox/widget/dinoforge \
  -Iports/firefox/media/cubeb_dinoforge -Iports/firefox/webrender-loom/include \
  ports/firefox/widget/dinoforge/nsDinoforgeWidget.cpp \
  ports/firefox/widget/dinoforge/nsDinoforgeAppShell.cpp \
  ports/firefox/media/cubeb_dinoforge/cubeb_dinoforge.cpp \
  ports/firefox/tests/test_firefox_port.cpp /tmp/firefox_posix.o /tmp/window_client.o \
  ports/firefox/webrender-loom/target/debug/libwebrender_loom.a \
  -lpthread -ldl -lm -o /tmp/test_firefox_port && /tmp/test_firefox_port
```

### 3. Applying to Upstream `mozilla-central`
```bash
./scripts/apply-to-mozilla-central.sh /path/to/mozilla-central --arch x86_64
```
