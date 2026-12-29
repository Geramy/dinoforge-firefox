# SpiderMonkey (`js`) Cross-Compilation for DinoForgeOS

Cross-compiles upstream Mozilla SpiderMonkey (`mozilla-central` `esr128`, `js/src`)
as an ELF64 dynamically linked shell binary (`ports/firefox/spidermonkey/out/{aarch64,x86_64}/js`)
for both `aarch64-unknown-dinoforge` and `x86_64-unknown-dinoforge`.

## Enabled Features
- **JIT (Baseline + IonMonkey)** with strict **W^X** (`ProcessExecutableMemory.cpp`
  toggles committed pages between `PROT_READ | PROT_WRITE` and `PROT_READ | PROT_EXEC`
  via `mprotect` -> `DF_SYS_VMO_PROTECT`; never `RWX`).
- **AArch64 I-Cache Coherency** (`MozCpu-vixl.cpp`) uses `dsb ish; isb` in EL0
  and relies on kernel `VmoProtect` (`ic ialluis`) when flipping RW -> RX.
- **WebAssembly + Wasm SIMD** with hardware trap handling (`WasmSignalHandlers.cpp`)
  via `DF_SYS_FAULT_HANDLER_REG` (syscall `28`) for both AArch64 and x86_64
  (on x86_64, `wasmTrapInstruction()` emits an 8-byte `testb $0, 0x0` `#PF`
  so `EXCEPTION_PF` handles both OOB memory faults and explicit Wasm traps).
- **Intl / ICU Unicode API** (`--with-intl-api`, in-tree ICU configured for `__dinoforge__`).

## Usage

```bash
# Build both aarch64 and x86_64 SpiderMonkey shells:
./ports/firefox/spidermonkey/scripts/build-spidermonkey.sh all

# Verify ELF64 dynamic linking (libc.so, libc++.so.1, libc++abi.so.1, libunwind.so.1, ld-dino.so):
/opt/homebrew/opt/llvm@21/bin/llvm-readelf -l -d ports/firefox/spidermonkey/out/aarch64/js

# Run live QEMU tests (isolated under target/gkq2-work):
python3 ports/firefox/spidermonkey/scripts/run-qemu-js-tests.py --arch both
```
