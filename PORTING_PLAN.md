# Firefox (Mozilla Gecko) Porting Roadmap for DinoForgeOS

Porting upstream **Mozilla Firefox** (C++20 Gecko + SpiderMonkey + Rust `gkrust` / Stylo / WebRender / Necko / NSS) onto DinoForgeOS is organized into 5 concrete engineering stages:

| Stage | Subsystem | DinoForgeOS Implementation | Status |
| :--- | :--- | :--- | :--- |
| **Stage 1** | **C11/POSIX/NSPR Runtime & W^X Memory** | `runtime/sdk/libdino/src/libdino.c` + `firefox_posix.c` (`mmap`/`munmap`/`mprotect` W^X, futex `pthread_mutex`/`cond`/`once`/`key`, `clock_gettime`, `nanosleep`, `getrandom`, `df_resolve_ipv4`, IPC channels) | **Implemented & Tested** |
| **Stage 1B** | **Rust `gkrust` Target Specs & `mozconfig`** | `ports/firefox/targets/{aarch64,x86_64}-unknown-dinoforge.json` + `mozconfig.dinoforge-{aarch64,x86_64}` | **Implemented** |
| **Stage 2** | **Gecko Platform Widget & WebRender Bridge** | `ports/firefox/widget/dinoforge/nsDinoforgeWidget.{h,cpp}` (`WebRenderLoomSurface` dirty-rect scanout + `DinoforgeWindow` mouse/touch/Swype dispatcher) | **Skeleton Implemented & Tested** |
| **Stage 3** | **Dynamic Linker (`ld-dino.so`), `libstdc++`/`libc++`, `musl` / full POSIX sysroot** | Needed for `libxul.so`, `libnss3.so`, `libnspr4.so`, and Widevine GMP CDM shared objects (`dlopen`/`dlsym`, full `epoll`, `pthread_create` kernel threads, `fork`/`exec` or `posix_spawn`) | **Next Kernel/Sysroot Milestone** |
| **Stage 4** | **Upstream `mozilla-central` `mach build` + `cubeb-dinoforge` Audio + Adreno 810 / RDNA Loom WebRender GPU** | Cross-compile `spidermonkey` standalone (`js` shell) first -> `libnspr`/`libnss` -> `libxul` + `firefox` binary -> hardware-accelerated WebRender via `Loom` + `qcom-lpass` audio | **Planned** |

## Running the Local Port Shim Verification Suite
```bash
clang -DDF_HOST_TEST -Iruntime/sdk/libdino/include -c runtime/sdk/libdino/src/firefox_posix.c -o /tmp/firefox_posix.o
clang++ -std=c++20 -DDF_HOST_TEST -Iruntime/sdk/libdino/include -Iports/firefox/widget/dinoforge \
  ports/firefox/widget/dinoforge/nsDinoforgeWidget.cpp \
  ports/firefox/tests/test_firefox_port.cpp /tmp/firefox_posix.o -o /tmp/test_firefox_port && /tmp/test_firefox_port
```
