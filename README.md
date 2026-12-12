# TurfGrid: High-Concurrency Real-Time Territory War System

**TurfGrid** is a high-concurrency Client-Server multiplayer territory capture system written in POSIX C11 for Linux — a terminal-based real-time turf battle across a shared **500 x 500 = 250,000-tile** battlefield divided among **RED, BLUE, YELLOW, and GREEN** factions.

The system demonstrates core Linux systems programming mechanisms (**Multi-Process Preforking, Multi-Threading, POSIX Shared Memory IPC, Process-Shared Read-Write & Robust Locks**) and modular software architecture (**Static Library Encapsulation `libturf.a`, Custom Binary Protocol, Security & Fault Tolerance**).

---

## 1. Key Features & Technical Specifications

| Module | TurfGrid Implementation | Source Files |
| :--- | :--- | :--- |
| **Multi-Process Server** | Master Process + **8 Preforked Worker Processes** (`fork` + `poll`) + **1 Dedicated Monitor Process** | `src/server/server.c` |
| **IPC & Synchronization** | **POSIX Shared Memory** (`shm_open` + `mmap`) protected by `PTHREAD_PROCESS_SHARED` **`pthread_rwlock_t`** & **`PTHREAD_MUTEX_ROBUST`** | `src/server/ipc.c`, `include/common.h` |
| **ACID Consistency** | Atomic tile ownership transfer guarantees invariant $\sum_{i=0}^{4} \text{team\_tiles}[i] \equiv 250,000$ under 100+ concurrent writers | `src/server/ipc.c` |
| **Multi-Threaded Client** | **Interactive Mode**: UI Render/Input Thread + Network Sync/Heartbeat Thread (`pthread`)<br>**Stress Mode**: **100+ Concurrent AI Threads** synchronized via `pthread_barrier_t` | `src/client/ui.c`, `src/client/stress.c` |
| **Performance Telemetry** | High-resolution **Throughput (TPS)** & **Latency Distribution (Avg / Min / P50 / P95 / P99 / Max ms)** | `src/client/stress.c` |
| **Custom Binary Protocol** | Custom binary framing (no HTTP/WebSocket); fixed **12-byte Network-Byte-Order Header** (`length`, `opcode`, `checksum`, `seq_num`) + binary payloads | `include/proto.h`, `src/lib/proto.c` |
| **Library Encapsulation** | Shared TCP stream wrappers, CRC16/XOR codec, and atomic logger compiled into **`build/libturf.a`** | `src/lib/*.c`, `Makefile` |
| **Security Mechanisms** | 1. **Login Handshake** (`OP_LOGIN_REQ`)<br>2. **CRC-16-CCITT Integrity Check**<br>3. **64-bit Rolling XOR Payload Encryption** + **Server Anti-Cheat** | `src/lib/proto.c`, `src/server/server.c` |
| **Fault Tolerance** | 1. **Graceful Shutdown** (`SIGINT`/`SIGTERM` child reaping + `.ppm` snapshot + `shm_unlink`)<br>2. **Keep-Alive Heartbeat & Auto-Reconnect**<br>3. **Socket `SO_RCVTIMEO` & Ghost Session Sweeper** | `src/server/server.c`, `src/client/ui.c` |

---

## 2. Architecture & Directory Structure

```text
TurfGrid/
├── Makefile                  # Automated build & run targets
├── README.md                 # System architecture, protocol spec & usage guide
├── include/
│   ├── common.h              # 500x500 constants, TeamID, TurfSharedState SHM layout
│   ├── proto.h               # 12-byte PacketHeader, OpCodes, binary payload structs
│   ├── net.h                 # TCP stream read_n/write_n & socket timeout API
│   ├── logger.h              # Process/thread-safe colored logging interface
│   ├── ipc.h                 # POSIX SHM & ACID territory manipulation API
│   └── client_app.h          # Interactive TUI, Stress Engine & Security Suite entry points
├── src/
│   ├── lib/                  # Packaged into static library build/libturf.a
│   │   ├── net.c             # EINTR-safe TCP framing & SO_RCVTIMEO / TCP_NODELAY
│   │   ├── proto.c           # Big-Endian serialization, CRC-16-CCITT, XOR cipher
│   │   └── logger.c          # flockfile()-protected atomic console logger
│   ├── server/
│   │   ├── ipc.c             # shm_open/mmap, rwlock/robust-mutex, 5x5 downsample, PPM export
│   │   └── server.c          # Master Prefork, Worker poll loop, Security gates, SIGINT cleanup
│   └── client/
│       ├── ui.c              # Ncurses dual-view (100x50 UTF-8 half-block '▀' & 1:1 Zoom)
│       ├── stress.c          # 100+ thread 4-faction AI swarm & P95/P99 latency benchmark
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

## 4. Quick Start & Demo Workflow (3 Terminals)

### Terminal 1 — Start Multi-Process Server
```bash
./server 8888
```
*Initializes `/turfgrid_shm` (260 KB), binds TCP port `8888`, and pre-forks 8 Worker Processes + 1 Monitor Process.*

### Terminal 2 — Launch Interactive Ncurses Battle UI
```bash
./client 127.0.0.1 8888 --name Player1 --team red
```
* **Controls**:
  * `W / A / S / D` or `Arrow Keys`: Move & paint a `5x5` territory brush
  * `Z`: Toggle between **500x500 Macro Overview** (UTF-8 half-block `▀`) and **1:1 Local Zoom** (`60x30`)
  * `Q`: Clean logout & exit

### Terminal 3 — Run 100-Thread 4-Faction Stress Benchmark
```bash
./client 127.0.0.1 8888 --stress 100 --duration 15
```
*Spawns 100 concurrent AI threads (25 RED, 25 BLUE, 25 YELLOW, 25 GREEN) charging from the four corners toward `(250, 250)`. After 15 seconds, outputs Throughput (TPS), Avg/P50/P95/P99 Latency, and verifies `Sum == 250,000 [PASS: 100% ACID CONSISTENT]`.*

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

## 6. Module Architecture & Team Responsibilities

| Member # | Member | Role | Assigned Functional Modules |
| :---: | :--- | :--- | :--- |
| **1** | Member 1 | **System Architect & Protocol Lead** | `Makefile`, `include/proto.h`, `src/lib/net.c`, `src/lib/proto.c`, `src/lib/logger.c` (`libturf.a`) |
| **2** | Member 2 | **Server & Lifecycle Engineer** | `src/server/server.c` (Master Prefork, Worker `poll` multiplexing, Security Gates, Graceful Shutdown) |
| **3** | Member 3 | **IPC & ACID Storage Engineer** | `include/common.h`, `src/server/ipc.c` (POSIX SHM, `pthread_rwlock_t`, Robust Mutex, `.ppm` Snapshot) |
| **4** | Member 4 | **Client UI & QA Stress Lead** | `src/client/ui.c`, `src/client/stress.c`, `src/client/client.c` (Ncurses Dual-View, 100-Thread Benchmark) |
