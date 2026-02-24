# Concurrent Execution Engine

A highly concurrent, multi-process orchestrator written in C++ using the POSIX C API. Designed to evaluate interacting programs (e.g., Reinforcement Learning environments and policies) in parallel, under strict hardware resource constraints (CPU, GPU, and memory slots).

This project demonstrates advanced system programming concepts, including Inter-Process Communication (IPC), custom synchronization primitives, graceful signal handling, and avoiding race conditions or deadlocks.



## Key Features

* **Multi-process Orchestration:** Utilizes `fork()` and `execv()` to dynamically spawn isolated processes for Environments and Policies.
* **Greedy Resource Management:** Implements custom token-based semaphores over POSIX pipes to strictly limit concurrent CPU, GPU, and RAM usage.
* **Asynchronous Ordered Output:** Guarantees that results of parallel tests are printed in the exact order they were submitted, regardless of execution time.
* **Robust IPC Communication:** Facilitates bidirectional data streaming between interacting child processes strictly through the parent orchestrator, enabling precise resource tracking.

## Technical Challenges Solved

This project tackles several classic system programming pitfalls:

1. **Ordered Output from Asynchronous Tasks:** Tests finish in random order. Built a dedicated, detached `Printer` process that uses a `std::map` as a reorder buffer. It asynchronously collects "finished" signals from `Runner` processes, buffers the output in temporary files, and flushes them to `stdout` strictly sequentially.
2. **Zombie Reaping & FD Leaks:** Implemented non-blocking `waitpid` loops (`WNOHANG`) to continuously reap orphaned child processes. Enforced `FD_CLOEXEC` on all internal control pipes to prevent leaking file descriptors into the `exec`'d environments.
3. **Signal-Resistant Waiting (Graceful Shutdown):** Wired custom `sigaction` handlers for `SIGINT` to trigger a safe shutdown sequence. Handled `EINTR` interrupts during system calls to ensure the orchestrator cleans up temporary files, kills active children, and releases tokens even during abrupt termination.

## Architecture Overview

The system consists of several distinct process roles:
* **Spawner (Main):** Parses input, initializes resource token pipes, and spawns `Runner` processes as long as RAM slots are available.
* **Runner:** Represents a single test instance. It spawns the `Environment` and `Policy` processes, routes data (states/actions) between them, and acquires/releases CPU/GPU tokens greedily before each interaction.
* **Environment / Policy:** External executables running the actual RL logic. They communicate strictly via `stdin` and `stdout`, which are securely duped (`dup2`) to IPC pipes by the Runner.
* **Printer:** A background process dedicated to reading completion signals and printing results sequentially to maintain the `ORDERED_OUTPUT` requirement.