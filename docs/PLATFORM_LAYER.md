# nxrt platform layer (`nxrt::os`) — design

Status: implemented by the cross-platform refactor (2026-12). Supersedes the `port-native/` shim.

## Goal

One runtime source tree that builds natively on **Windows (MSVC, clang-cl, llvm-mingw)** and
**Linux (clang/gcc)** with feature parity: the same code, the same behaviour, no fake
`windows.h`, no duplicated runtime tree. The Windows backend is the Win32 API the runtime was
written against; the POSIX backend is pthreads/mmap/clock_gettime plus Linux-specific
facilities where they exist (memfd sections, `/proc` maps, `SIGSEGV` guard pages).

## Shape

```
include/nxrt/os.h              the whole HAL: types, functions, constants  (what runtime code includes)
src/os/win/*.cpp               Windows backend  (Win32 API; MSVC and mingw)
src/os/posix/*.cpp             POSIX backend    (pthreads, mmap, /proc, signalfd-free VEH emulation)
```

Runtime sources include **only** `nxrt/os.h`. They never include `<windows.h>`. The backend
is selected by CMake: `src/os/win` on `WIN32`, `src/os/posix` otherwise.

## API groups (all in `namespace nxrt::os`)

| group | provides | Win32 source | POSIX source |
|---|---|---|---|
| **time** | `qpc_ticks()`, `qpc_hz()`, `qpc_ns()`, `tick_ms64()`, `wall_filetime_100ns()`, `sleep_ms()`, `sleep_ns()` (high-resolution), `yield()` | QPC/QPF, `GetTickCount64`, `GetSystemTimePreciseAsFileTime`, high-res waitable timer | `CLOCK_MONOTONIC`, `CLOCK_REALTIME`, `clock_nanosleep(TIMER_ABSTIME)` |
| **sync** | `Mutex` (SRW), `Condition` (CV), `event`/`semaphore` handles, `wait_one()`, `wait_any()`, `once` | SRWLOCK, CONDITION_VARIABLE, events | `pthread_rwlock_t` (or mutex), `pthread_cond_t`, semaphores |
| **thread** | `Thread` (create/join/detach, stack size), `thread_id()`, `current_thread_handle()`, `thread_priority`, `thread_affinity`, `thread_ideal_processor`, `thread_boost`, `thread_name`, `suspend`/`resume`/`get_context` | `CreateThread` etc. | pthreads, `sched_setscheduler`/`nice`, `pthread_setaffinity_np`, `pthread_setname_np`, **signals for suspend/context** |
| **fiber** | `fiber_create`, `fiber_switch`, `fiber_delete`, `fiber_current` | Win32 fibers | `ucontext_t` (makecontext/swapcontext) |
| **memory** | `vm_reserve`, `vm_commit`, `vm_decommit`, `vm_release`, `vm_protect`, `vm_query`, `MemoryInfo`, `Prot`, `section_create/map/unmap` (pagefile section + alias views at fixed addresses) | `VirtualAlloc/Free/Protect/Query`, `CreateFileMapping(SEC_RESERVE)`, `MapViewOfFileEx` | `mmap(PROT_NONE, MAP_NORESERVE)`, `mprotect`, segment table + `/proc/self/maps`, `memfd_create` + `mmap(MAP_FIXED)` |
| **write watch** | `write_watch_arm`, `write_watch_poll`, `write_watch_reset` | `MEM_WRITE_WATCH` + `GetWriteWatch` | `/proc/self/pagemap` soft-dirty baseline tracking (page protections are never altered) |
| **fault handling (VEH)** | `fault_handler_add(cb, first)`, `fault_handler_remove(h)`, `FaultInfo` | `AddVectoredExceptionHandler` | `sigaction(SIGSEGV/SIGBUS/SIGFPE/SIGILL)` trampoline with `sigsetjmp`/`siglongjmp` *only* for the faulting instruction — **not** used for control flow; handlers run on the faulting thread's alternate signal stack and may fix the mapping and return |
| **process** | `process_id()`, `process_terminate(code)`, `process_memory_info()`, `system_memory_info()`, `cpu_info()`, `cpu_count()`, `logical_processor_info()`, `executable_path()`, `module_path()` | Win32 | `/proc/self/stat`, `sysconf`, `/proc/cpuinfo`, `readlink(/proc/self/exe)` |
| **files** | `File` (RAII, `read_at`, `write_at`, `size()`, `flush()`), `file_open`, `file_create`, `file_move_replace`, `file_delete`, `file_attributes`, `file_exists`, `dir_create`, `temp_dir`, `path` helpers | CreateFile/ReadFile/WriteFile/SetFilePointerEx | open/pread/pwrite/fsync/rename |
| **string** | `utf8_to_wide`, `wide_to_utf8` (strict, like `MB_ERR_INVALID_CHARS`) | MultiByteToWideChar | iconv-free hand UTF-8↔UTF-32 converter |
| **library** | `library_load`, `library_symbol`, `library_free` | LoadLibrary/GetProcAddress | dlopen/dlsym |
| **crypto** | `random_bytes()` | BCryptGenRandom | getrandom()/urandom |
| **misc** | `last_error()`/`set_last_error()` (platform error codes), `console_write()` | Win32 | errno-based |

## Fault handling design (the key Linux feature-parity item)

Windows: a VEH handler runs on the faulting thread with the `EXCEPTION_RECORD`, may change page
protection and return `EXCEPTION_CONTINUE_EXECUTION`; the instruction re-executes.

POSIX: `sigaction` with `SA_SIGINFO | SA_ONSTACK`. The trampoline records the fault address
and access kind (read/write/exec from `ucontext_t`'s `REG_ERR`), calls each registered handler
in registration order (first-registered runs first), and if one returns "continue", `sigreturn`
resumes at the faulting instruction. Handlers are async-signal-safe by construction: the
registered callbacks only touch lock-free state and call `mprotect`. This gives Linux the
same lazy heap commit, write tracking, and guarded texture reads Windows has.

For the **crash handler** the POSIX backend installs a `SIGSEGV`/`SIGABRT` handler that builds
the report from `ucontext_t` (registers) and `backtrace()`, then re-raises with `SIG_DFL`.

## Thread suspend / context on Linux

Linux has no `SuspendThread`. The POSIX backend sends `SIGUSR1` (a dedicated signal) to the
target thread via `pthread_kill`, whose handler blocks on a per-thread futex until resumed,
recording its `ucontext_t` into the thread record first. `os::thread_get_context` waits for
that record. Deadlock-safe: the signal is delivered on an alternate stack and only when the
thread is not itself in the suspend path.

## What stays platform-specific by design (build-selected, not shimmed)

These use APIs with no reasonable POSIX equivalent; each has a `#if` split with a native
fallback so behaviour degrades gracefully, never silently:

| file | Windows | Linux |
|---|---|---|
| `src/services/audio_xaudio2.cpp` | XAudio2 sink | `audio_sdl.cpp`: SDL3 sink (same `AudioSink` interface) |
| `src/services/audio_devices.cpp` | MMDevice enumeration | SDL3 audio device enumeration |
| `src/media/movie_mf.cpp` | Media Foundation demux | not built; the dav1d decoder path (`movie_dec.cpp`/`movie_vdec.cpp`) covers XC3's AV1 movies |
| `src/services/album.cpp` | WIC screenshot encode | SDL3/`stb_image_write`-free PNG encoder via SDL3 surfaces or raw BMP |
| `src/services/amiibo.cpp` | SetupAPI/HID | hidraw (Linux `/dev/hidraw*`) |
| `src/gfx/extras/win_display.cpp` | DXGI HDR query | not available (returns invalid; HDR falls back) |
| `src/gfx/extras/temporal_dlss.cpp`, `framegen_ffx.cpp`, `temporal_ffx.cpp` | Streamline / DLL loading | stubs (DLSS is Windows-only by NVIDIA's design; FFX via Vulkan works on both) |
| `src/diag/symbols.cpp` | PE CodeView + MSVC map | ELF: `dladdr` + `.symtab` (or the generated `.names` sidecar) |
| `apps/launcher/` | plain Win32 GUI | not built; the cross-platform Tauri launcher (`launcher/`) is the Linux launcher |

## Removed

* `port-native/shim/` (fake `windows.h`), `port-native/host/` (its implementation), and the
  duplicated `port-native/src-tree/runtime/` + `port/src-tree/runtime/` trees.
* `NXRT_NATIVE` as a preprocessor switch. Platform branches use `nxrt::os` or `_WIN32`.

## Build and test

```bash
./build.sh native            # Linux ELF:   build/native/xc3_boot  (./run.sh native)
./build.sh mingw             # Windows PE:  build/mingw/xc3_boot.exe (./run.sh mingw, under Wine)
./build.sh tests             # the test executables of the flavour + ctest
```

The runtime's test suite registers the **fefw** game module (the upstream reference game, whose
controls vocabulary and title facts the tests were written against); `xc3ns2` is the game that
ships. Both modules are built (`-DNXRT_GAMES="xc3ns2;fefw" -DNXRT_TEST_GAME=fefw`).

## Findings from bringing the layer up (worth knowing when touching the Linux backend)

* `kFileMap*` and `kPage*` overlap numerically (`kFileMapWrite == kPageReadonly`). A section view's
  access is translated by `section_view` itself; `prot_from_win32` accepts `kPage*` only. Mapping
  them together made every read-only protection read-write.
* `sigsetjmp(buf, 1)`: the mask must be saved. A `siglongjmp` out of the SIGSEGV handler with an
  unsaved mask leaves SIGSEGV blocked, and the next fault kills the process.
* A condition variable's counter is bumped under the *same* mutex the waiter checks it under, or a
  wake lands between the check and the sleep and is lost.
* `pthread_exit` skips the trampoline: thread-exit bookkeeping runs from a `pthread_cleanup_push`
  handler so `join()` works however a thread ends.
* Linux reports `R` for running *and* runnable threads: the starvation guard needs the CPU-time
  delta as well as the context-switch count.
* Statics are destroyed in unspecified order across translation units: the command-buffer pool is
  deliberately leaked at exit so `CmdBytes::release()` never runs against a destroyed pool.
* `VammManager::InitializeIfEnabled` is called by `xc3_boot` on the first `AllocateAddressRegion`
  (gated by `p.system_resource_size = 0x1e000000` in `games/xc3ns2/xc3ns2_core.cpp`), because nothing in
  XC3's ExeFS calls the initializer itself. Set `XC3_NO_VAMM=1` to disable the hook for experiments.
* Linux write watch uses `/proc/self/pagemap` soft-dirty baselines rather than read-only `mprotect` +
  `SIGSEGV`, because XC3's VAMM allocator writes free-list nodes into watched pages and observed corrupted
  nodes under fault-based write tracking.
* Free-memory queries in `os_memory.cpp` cut existing free records on reservation and answer gaps directly
  from the segment table, avoiding repeated `/proc/self/maps` rescans (reducing address-region mapping from
  ~60 s to ~2 s).
