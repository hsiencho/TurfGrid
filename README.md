# TurfGrid: High-Concurrency Real-Time Territory War System

**TurfGrid** is a high-concurrency Client-Server multiplayer territory capture system written in POSIX C11 for Linux — a terminal-based real-time turf battle across a shared **500 x 500 = 250,000-tile** battlefield contested by **RED, BLUE, YELLOW, and GREEN** factions.

The system demonstrates core Linux systems programming mechanisms (**Multi-Process Preforking, Multi-Threading up to 2,000+ Concurrent Bots, POSIX Shared Memory IPC, Process-Shared Read-Write & Robust Locks**) and modular software architecture (**Static Library Encapsulation `libturf.a`, Custom Binary Protocol, Decentralized Weighted Movement Heuristic, Security & Fault Tolerance**).

---

## 1. Key Features & Technical Specifications

| Module | TurfGrid Implementation | Source Files |
| :--- | :--- | :--- |
| **Multi-Process Server** | Master Process + **8 Preforked Worker Processes** (`fork` + `poll`, 640 sockets/worker) + **1 Dedicated Monitor Process** | `src/server/server.c` |
| **IPC & Synchronization** | **POSIX Shared Memory** (`shm_open` + `mmap`, ~410 KB) protected by `PTHREAD_PROCESS_SHARED` **`pthread_rwlock_t`** & **`PTHREAD_MUTEX_ROBUST`** | `src/server/ipc.c`, `include/common.h` |
| **ACID Consistency** | Atomic tile ownership transfer guarantees invariant $\sum_{i=0}^{4} \text{team\_tiles}[i] \equiv 250,000$ under 2,000+ concurrent writers | `src/server/ipc.c` |
| **Multi-Threaded Client** | **Interactive Mode**: UI Render/Input Thread (`WASD` + `Z` Zoom) + Network Sync/Heartbeat Thread (`pthread`)<br>**Stress Mode**: **20 / 100 / 1,000 / 2,000 Concurrent Bot Threads** synchronized via mutex-condvar start gate | `src/client/ui.c`, `src/client/stress.c` |
| **Weighted Bot Heuristic** | Two-phase per-bot autonomous controller (`choose_bot_move()`): **Phase 1 Random Walk Dispersion** followed by **Phase 2 8-Direction Weighted Local-Radar Scoring** (blank expansion vs. enemy takeover vs. friendly penalty + momentum) | `src/client/stress.c`, `src/server/ipc.c` |
| **Performance Telemetry** | High-resolution **Throughput (TPS)**, **Success / Failure Rate (%)**, and **Latency Distribution (Avg / Min / P50 / P95 / P99 / Max ms)** | `src/client/stress.c` |
| **Custom Binary Protocol** | Custom binary framing (no HTTP/WebSocket); fixed **12-byte Network-Byte-Order Header** (`length`, `opcode`, `checksum`, `seq_num`) + binary payloads | `include/proto.h`, `src/lib/proto.c` |
| **Library Encapsulation** | Shared TCP stream wrappers, `RLIMIT_NOFILE` auto-tuning, CRC16/XOR codec, and atomic logger compiled into **`build/libturf.a`** | `src/lib/*.c`, `Makefile` |
| **Security Mechanisms** | 1. **Login Handshake** (`OP_LOGIN_REQ`)<br>2. **CRC-16-CCITT Integrity Check**<br>3. **64-bit Rolling XOR Payload Encryption** + **Server Anti-Cheat** | `src/lib/proto.c`, `src/server/server.c` |
| **Fault Tolerance** | 1. **Graceful Shutdown** (`SIGINT`/`SIGTERM` child reaping + `.ppm` snapshot + `shm_unlink`)<br>2. **Keep-Alive Heartbeat & Auto-Reconnect**<br>3. **Socket `SO_RCVTIMEO` & Ghost Session Sweeper** | `src/server/server.c`, `src/client/ui.c` |

---

## 2. Architecture & Directory Structure

```text
TurfGrid/
├── Makefile                  # Automated build & demo targets
├── README.md                 # System architecture, protocol spec & usage guide
├── include/
│   ├── common.h              # 500x500 constants, TeamID, TurfSharedState SHM layout
│   ├── proto.h               # 12-byte PacketHeader, OpCodes, 8-way radar binary structs
│   ├── net.h                 # TCP stream read_n/write_n, fd limit & socket timeout API
│   ├── logger.h              # Process/thread-safe colored logging interface
│   ├── ipc.h                 # POSIX SHM & ACID territory manipulation API
│   └── client_app.h          # Interactive TUI, Stress Engine & Security Suite entry points
├── src/
│   ├── lib/                  # Packaged into static library build/libturf.a
│   │   ├── net.c             # EINTR-safe TCP framing, RLIMIT_NOFILE & TCP_NODELAY
│   │   ├── proto.c           # Big-Endian serialization, CRC-16-CCITT, XOR cipher
│   │   └── logger.c          # flockfile()-protected atomic console logger
│   ├── server/
│   │   ├── ipc.c             # shm_open/mmap, rwlock/robust-mutex, 8-dir radar, PPM export
│   │   └── server.c          # Master Prefork, Worker poll loop, Security gates, SIGINT cleanup
│   └── client/
│       ├── ui.c              # Ncurses dual-view (100x50 UTF-8 half-block '▀' & 1:1 Zoom)
│       ├── stress.c          # 20..2000 thread weighted-radar bot engine & latency benchmark
│       └── client.c          # CLI argument parser & security verification runner
└── build/                    # Generated object files & libturf.a
```

---

## 3. Linux Environment Setup & Build Instructions

### Prerequisites (Ubuntu / Debian / Kali / WSL2)
```bash
sudo apt update
sudo apt install -y build-essential pkg-config libncursesw5-dev
```

### Compile All Targets (`libturf.a`, `server`, `client`)
```bash
make clean && make
```

---

## 4. Quick Start & Demo Workflow

### Terminal 1 — Start Multi-Process Server
```bash
./server 8888
```
*Automatically raises file-descriptor soft limits (`RLIMIT_NOFILE` up to `8192`), initializes `/turfgrid_shm` (~410 KB), binds TCP port `8888`, and pre-forks 8 Worker Processes + 1 Monitor Process.*

### Terminal 2 — Join the Battlefield Personally (`WASD` Interactive TUI)
```bash
./client 127.0.0.1 8888 --name Hsien --team red
```
* **Controls**:
  * `W / A / S / D` or `Arrow Keys`: Move & paint a `5x5` territory brush alongside live AI bots
  * `Z`: Toggle between **500x500 Macro Overview** (UTF-8 half-block `▀`) and **1:1 Local Zoom** (`60x30`)
  * `Q`: Clean logout & exit

### Terminal 3 — Multi-Scale Concurrency Benchmark (`20` / `100` / `1000` / `2000` Bots)
```bash
# Default visual pace (80 ms/step — smooth real-time territory expansion):
./client 127.0.0.1 8888 --stress 20   --duration 15 --delay 80
./client 127.0.0.1 8888 --stress 100  --duration 15 --delay 80
./client 127.0.0.1 8888 --stress 1000 --duration 15 --delay 80
./client 127.0.0.1 8888 --stress 2000 --duration 15 --delay 80

# Custom speed tuning:
#   --delay 150   -> Slower movement for observing individual AI trajectories
#   --delay 10    -> Fast high-pressure battle
#   --fast        -> Unthrottled max-load stress test (equivalent to --delay 0)
```
*Each bot independently runs an opening random walk followed by 8-direction weighted local-radar scoring (`blank` vs. `enemy` vs. `friendly` territory), outputting **Throughput (TPS)**, **Success / Failure Rate (%)**, **Avg / P50 / P95 / P99 Latency (ms)**, and verifying `Sum == 250,000 [PASS: 100% ACID CONSISTENT]`.*

### Security Verification & Graceful Shutdown
```bash
# Run automated Authentication, CRC16 Tamper, and Anti-Cheat tests:
./client 127.0.0.1 8888 --test-security

# Press Ctrl+C in Terminal 1 to trigger Graceful Shutdown:
# -> Reaps all child processes, exports final_turf_500x500.ppm, unlinks /dev/shm/turfgrid_shm
ls -lh final_turf_500x500.ppm /dev/shm/
```

---

## 5. Custom Binary Protocol Specification

Every frame uses a packed **12-byte Big-Endian Header** followed by an **XOR-encrypted Body**:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        Packet Length (4B)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|          OpCode (2B)          |       CRC16 Checksum (2B)     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       Sequence Number (4B)                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                 XOR-Encrypted Payload Body (0..N B)           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

---

## 6. Author & Module Ownership

**Author**: **Hsien-Chun Cho** (Solo Developer — Designed and implemented all system modules end-to-end)

| Module Area | Functional Scope | Source Files |
| :--- | :--- | :--- |
| **Protocol & Shared Library (`libturf.a`)** | 12-byte binary framing, CRC-16-CCITT, 64-bit XOR cipher, EINTR-safe TCP I/O, atomic logger | `Makefile`, `include/proto.h`, `src/lib/*.c` |
| **Multi-Process Server & Security** | Master Prefork pool, Worker `poll()` multiplexing, Auth/CRC/Anti-Cheat gates, `SIGINT` cleanup | `src/server/server.c` |
| **POSIX Shared Memory & ACID Engine** | `shm_open`/`mmap`, process-shared `rwlock` & robust mutex, 8-way local radar, `.ppm` snapshot | `include/common.h`, `src/server/ipc.c` |
| **Client Ncurses UI & Stress Benchmark** | Dual-view `WASD` TUI, 20–2,000 thread decentralized weighted bot engine, latency/failure telemetry | `src/client/ui.c`, `src/client/stress.c`, `src/client/client.c` |
