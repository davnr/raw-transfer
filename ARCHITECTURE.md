# ARCHITECTURE.md — `raw-transfer` internals

> **Scope.** This document describes the source code of `raw-transfer` as of commit
> `bd38a84` (branch `main`, 2026-11-26) plus the `tar` argument fixes committed with this
> revision. Struct sizes, offsets and line
> references refer to that source tree. It is written so that a reader who knows the
> basics of C (functions, pointers, structs, `malloc`) can follow the program
> from `main()` down to the individual system calls.

---

## Table of Contents

1. [Architectural Overview](#1-architectural-overview)
2. [File-by-File Module Analysis](#2-file-by-file-module-analysis)
3. [Execution Flow (Call Graph and Lifecycle)](#3-execution-flow-call-graph-and-lifecycle)
4. [Memory and Resource Management](#4-memory-and-resource-management)
5. [Error Handling and Edge Cases](#5-error-handling-and-edge-cases)
6. [Glossary of C Concepts Used](#6-glossary-of-c-concepts-used)

---

## 1. Architectural Overview

### 1.1 What the program does

`raw-transfer` copies a file (or a whole folder) from one Linux machine to another
**directly over Ethernet frames**. It does not use IP, TCP or UDP. Every packet is an
Ethernet frame that the program builds byte by byte and sends through a *raw socket*
(`AF_PACKET`). Because there is no IP stack, there is no routing: both machines must
share the same Ethernet broadcast domain (same switch or same virtual `veth` pair).

Reliability is not provided by TCP. It is implemented by the program itself as a
small protocol:

* the sender pushes numbered data fragments as fast as possible;
* the receiver keeps a **bitmap** of which fragments arrived and periodically sends a
  **NACK** (negative acknowledgement) listing the missing ones;
* the sender answers each NACK by re-reading the missing fragments from the file and
  re-sending them.

### 1.2 Conceptual model

Several architectural patterns coexist in the code. The most accurate description is
the following combination:

| Concept | Where it appears | Explanation in plain words |
|---|---|---|
| **Single process, single thread** | `main.c` | There are no threads and no `fork()`-based workers (the only `fork()` is a short-lived `tar` child). Everything runs in one loop. |
| **Polling event loop (cooperative multitasking)** | `main()` loop | Each iteration polls the keyboard (non-blocking `getch()`), runs one "tick" of the sender, one tick of the receiver, and possibly redraws the screen. Each tick does a bounded amount of work and returns. |
| **Finite State Machine (FSM)** | `AppState` enum in `protocol.h`, `switch`-like `if/else` chains in `sender_engine.c` and `receiver_engine.c` | A single variable `ctx->state` says what the program is doing (waiting for a PING, transferring, extracting an archive, ...). Each tick looks at that variable and does exactly one step. |
| **Shared state object (Model)** | `AppContext` in `protocol.h` | One big struct, a global `AppContext ctx` in `main.c`, is passed by pointer to every module. Modules communicate through its fields. |
| **View separated from logic (MVC-like)** | `ui_render.c` | `draw_interface()` only *reads* `AppContext` and paints it with ncurses. It never changes protocol state. |
| **Control plane vs. data plane** | `OP_PING`, `OP_PONG`, `OP_DONE`, `OP_DONE_REQ` (control) and `OP_DATA`, `OP_NACK` (data/recovery) | Control frames are few and are retried on timeouts. Data frames are many and are sent in batches. |
| **Client/server roles are dynamic** | `ctx->state` | There is no permanent server or client. The same binary can be a sender or a receiver; the role is chosen by the user pressing `[R]` (receive) or `[I]` (send). |

### 1.3 Protocol layering

```text
+--------------------------------------------------------------+
|  User (keyboard)           ->  ncurses TUI (ui_render.c)     |
+--------------------------------------------------------------+
|  Application logic: main.c (input routing, lifecycle)        |
|  Sender FSM (sender_engine.c)  |  Receiver FSM (receiver_..) |
+--------------------------------------------------------------+
|  Protocol frames (protocol.h): PING PONG DATA NACK DONE      |
+--------------------------------------------------------------+
|  Raw L2 socket: socket(AF_PACKET, SOCK_RAW, ETH_P_ALL)       |
|  Ethernet header: dst MAC | src MAC | EtherType 0x88B5        |
+--------------------------------------------------------------+
|  Linux kernel: AF_PACKET, NIC driver, veth / physical NIC    |
+--------------------------------------------------------------+
```

The EtherType `0x88B5` is in the IEEE 802 *local experimental* range, so it does not
collide with IPv4 (`0x0800`), ARP (`0x0806`) or IPv6 (`0x86DD`). Every frame that is
not `0x88B5` is ignored by the program, even though the kernel delivers it to the
socket.

### 1.4 Module dependency diagram (compile-time `#include` graph)

The first diagram shows which file includes which. Arrows point from the *includer*
to the *included* file. Header files are shown in a separate subgraph.

```mermaid
flowchart TD
    subgraph HEADERS["Header files (.h)"]
        P["protocol.h<br/>types, constants, AppContext"]
        SU_H["system_utils.h"]
        NC_H["network_core.h"]
        FB_H["file_browser.h"]
        UI_H["ui_render.h"]
        SE_H["sender_engine.h"]
        RE_H["receiver_engine.h"]
    end

    subgraph SOURCES["Source files (.c)"]
        MAIN["main.c<br/>entry point and loop"]
        NC["network_core.c<br/>interfaces, raw socket, MTU"]
        FB["file_browser.c<br/>directory listing"]
        UI["ui_render.c<br/>ncurses drawing"]
        SU["system_utils.c<br/>time, signals, tar"]
        SE["sender_engine.c<br/>sender FSM"]
        RE["receiver_engine.c<br/>receiver FSM"]
    end

    NC_H --> P
    FB_H --> P
    UI_H --> P
    SE_H --> P
    RE_H --> P

    MAIN --> P
    MAIN --> SU_H
    MAIN --> NC_H
    MAIN --> FB_H
    MAIN --> UI_H
    MAIN --> SE_H
    MAIN --> RE_H

    NC --> NC_H
    FB --> FB_H
    UI --> UI_H
    SU --> SU_H
    SE --> SE_H
    SE --> SU_H
    RE --> RE_H
    RE --> SU_H
```

> Note: `system_utils.h` does not include `protocol.h`. It is a leaf header that only
> pulls in `<signal.h>`. `receiver_engine.c` and `sender_engine.c` include
> `system_utils.h` directly to reach `current_time_ms()` and `execute_tar_safe()`.

### 1.5 Runtime dependency diagram (who calls whom)

The second diagram shows the *runtime* relationships: which module calls which
function during execution.

```mermaid
flowchart LR
    MAIN["main()"] --> INIT_S["sender_engine_init()"]
    MAIN --> INIT_R["receiver_engine_init()"]
    MAIN --> INIT_UI["init_tui()"]
    MAIN --> DISC["discover_interfaces()"]
    MAIN --> INPUT["handle_user_input()"]
    MAIN --> TICK_S["sender_engine_tick()"]
    MAIN --> TICK_R["receiver_engine_tick()"]
    MAIN --> DRAW["draw_interface()"]
    MAIN --> CLEAN["cleanup_tui()"]

    INPUT --> SETUP["setup_network()"]
    SETUP --> SETUPFAIL["setup_fail()"]
    INPUT --> LOADDIR["load_directory()"]
    INPUT --> RESET["reset_transfer_context()"]

    TICK_S --> PING["send_ping()"]
    TICK_S --> TARSAFE["execute_tar_safe()"]
    TICK_S --> DRAINC["drain_control()"]
    DRAINC --> RETX["retransmit_fragments()"]
    TICK_S --> DONEREQ["send_done_request()"]

    TICK_R --> PONG["send_pong()"]
    TICK_R --> DONE["send_done()"]
    TICK_R --> SANITIZE["sanitize_filename()"]
    TICK_R --> MATCH["ping_matches_transfer()"]
    MATCH --> SANITIZE
    TICK_R --> TARSAFE

    LOADDIR --> CMP["compare_entries() via qsort"]
```

---

## 2. File-by-File Module Analysis

The project has 7 `.c` files and 7 `.h` files. This section covers them in
dependency order: the shared definitions first, then the leaf modules, then the two
protocol engines, and finally the entry point.

| # | File(s) | Lines (`.c`) | Role |
|---|---|---|---|
| 2.1 | `protocol.h` | 180 | Shared constants, wire structures, state enum, `AppContext` |
| 2.2 | `system_utils.h/.c` | 20 / 42 | Clock, signal flag, safe `tar` execution |
| 2.3 | `network_core.h/.c` | 13 / 135 | Interface discovery, raw socket setup, MTU negotiation |
| 2.4 | `file_browser.h/.c` | 12 / 71 | Directory listing and sorting |
| 2.5 | `ui_render.h/.c` | 14 / 89 | ncurses initialisation and rendering |
| 2.6 | `sender_engine.h/.c` | 16 / 483 | Sender state machine and data transmission |
| 2.7 | `receiver_engine.h/.c` | 16 / 538 | Receiver state machine, reassembly, NACK generation |
| 2.8 | `main.c` | 266 | Entry point, input routing, main loop, cleanup |

Two small supporting files are also in the repository: `code/Makefile` (build rules)
and `scripts/veth-test.sh` (creates the virtual Ethernet pair used for local testing).

---

### 2.1 `protocol.h` — the shared vocabulary

**Purpose.** This is the single source of truth for everything both peers must agree
on: the frame layout that travels on the wire, the opcodes, the sizes, the state
machine states, and the big `AppContext` object that every module shares. It is
included (directly or indirectly) by every other file except `system_utils.h/.c`.

**Include guards.** The file starts with `#ifndef PROTOCOL_H` / `#define PROTOCOL_H`
and ends with `#endif`. Without the guard, including the file twice in one translation
unit (one `.c` file after preprocessing) would redefine the structs and the compiler
would fail.

#### 2.1.1 Constants (`#define`)

| Macro | Value | Meaning |
|---|---|---|
| `CUSTOM_ETHERTYPE` | `0x88B5` | EtherType that identifies our frames. |
| `OP_PING` | `0` | Sender broadcasts "is anybody there?" with transfer metadata. |
| `OP_PONG` | `1` | Receiver accepts and sends back the negotiated parameters. |
| `OP_DATA` | `2` | One file fragment. |
| `OP_NACK` | `3` | Receiver lists missing fragment numbers. |
| `OP_DONE` | `4` | Receiver confirms the file is complete. |
| `OP_DONE_REQ` | `5` | Sender asks the receiver to repeat `OP_DONE` (lost-frame recovery). |
| `BATCH_SIZE` | `256` | Frames per `sendmmsg` / `recvmmsg` system call. |
| `MAX_JUMBO_PAYLOAD` | `8950` | Largest payload per data frame (fits a 9000-byte MTU). |
| `MAX_DIR_ENTRIES` | `1024` | Capacity of the file-browser list. |
| `MIN_FRAME_LEN` | `(14 + sizeof(struct file_meta))` = `22` | Smallest valid frame: Ethernet header (14 bytes) plus our metadata (8 bytes). |

The `OP_*` values are plain numbers stored in one byte (`opcode`). Keeping them as
`#define` integers (rather than an `enum`) makes their wire value explicit and
independent of the compiler.

#### 2.1.2 Endianness helpers

```c
static inline uint64_t raw_bswap64(uint64_t v);
static inline uint64_t raw_hton64(uint64_t v);
static inline uint64_t raw_ntoh64(uint64_t v);
```

* **Why they exist.** The standard library provides `htons`/`htonl` (16- and 32-bit
  "host to network" conversions) but no 64-bit version. Network byte order is
  big-endian. A PC with an x86 CPU is little-endian, so a 64-bit file size must be
  byte-swapped before it is sent.
* **`raw_bswap64`** builds the reversed value one byte at a time:
  `r = (r << 8) | ((v >> (i*8)) & 0xFF)`. Each step shifts the accumulator left by one
  byte and inserts the next least significant byte of `v`.
* **`raw_hton64`** checks at compile time whether the target is big-endian
  (`__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__`). If so, nothing is swapped; otherwise
  `raw_bswap64` is applied.
* **`raw_ntoh64`** simply calls `raw_hton64`, because byte swapping is its own inverse.

Both helpers are `static inline`: the body is copied into every `.c` that uses them
and the compiler is free to inline it, so there is no function call overhead.

#### 2.1.3 Wire structures

All wire structures use `__attribute__((packed))`. Without it, the compiler could add
invisible padding bytes between fields (for alignment) and the bytes in memory would
no longer match the bytes on the cable.

**`struct file_meta`** — the 8-byte metadata block carried by every frame.

```c
struct file_meta {
    uint8_t  opcode;      // what kind of frame this is (OP_*)
    uint32_t seq_num;     // fragment number, 1-based, network byte order
    uint16_t data_size;   // payload bytes in this frame, network byte order
    uint8_t  is_eof;      // 1 if this is the last fragment of the file
} __attribute__((packed));
```

Field offsets inside the struct: `opcode` at 0, `seq_num` at 1, `data_size` at 5,
`is_eof` at 7; total size 8 bytes (measured with `sizeof`).

**`struct handshake_info`** — the body of a PING (267 bytes, measured).

```c
struct handshake_info {
    uint64_t total_bytes;   // full file size, network byte order (raw_hton64)
    uint16_t sender_mtu;    // sender's MTU, network byte order
    uint8_t  is_dir;        // 1 if a folder (sent as a .tar archive)
    char     filename[256]; // base name, NUL-terminated, at most 255 characters
} __attribute__((packed));
```

**`struct handshake_response`** — the body of a PONG (6 bytes, measured).

```c
struct handshake_response {
    uint16_t negotiated_mtu;   // MTU both sides will use
    uint32_t total_fragments;  // number of data frames the sender must send
} __attribute__((packed));
```

**`struct custom_frame`** — a complete frame as it appears in memory (8972 bytes,
measured). This is the type received from the kernel and the type the control frames
are built in.

```c
struct custom_frame {
    unsigned char dest_mac[6];                 // offset 0
    unsigned char src_mac[6];                  // offset 6
    unsigned short ether_type;                 // offset 12 (network byte order)
    struct file_meta meta;                     // offset 14, 8 bytes
    unsigned char payload[MAX_JUMBO_PAYLOAD];  // offset 22, up to 8950 bytes
} __attribute__((packed));
```

The first 14 bytes are the standard Ethernet header. Bytes 14–21 are `file_meta`.
Everything from byte 22 onwards is the payload. `offsetof(payload) = 22` and
`offsetof(meta) = 14` were verified.

**`struct nack_payload`** — the body of a NACK (1398 bytes, measured).

```c
struct nack_payload {
    uint16_t count;           // how many entries in `sequences` are valid
    uint32_t sequences[349];  // missing fragment numbers, network byte order
} __attribute__((packed));
```

A NACK frame therefore weighs `22 + 2 + 349*4 = 1420` bytes on the wire. The value
349 is not explained in the source; it keeps the NACK frame below the size of a
standard 1500-byte MTU frame (1514 bytes including the Ethernet header), so NACKs
never need jumbo frames.

#### 2.1.4 The state enum

```c
typedef enum {
    STATE_SELECT_INTERFACE,       // startup: pick a network interface
    STATE_IDLE,                   // interface chosen, waiting for R or I
    STATE_BROWSE_FILES,           // sender: file browser open
    STATE_RECEIVER_WAITING_PING,  // receiver: listening for a PING
    STATE_RECEIVER_RECEIVING,     // receiver: data is arriving
    STATE_RECEIVER_EXTRACTING,    // receiver: untarring a folder
    STATE_SENDER_ARCHIVING,       // sender: running tar on a folder
    STATE_SENDER_SENDING_PING,    // sender: about to send the PING
    STATE_SENDER_WAITING_PONG,    // sender: PING sent, waiting for PONG
    STATE_SENDER_TRANSFERRING,    // sender: pushing data frames
    STATE_SENDER_WAITING_NACK,    // sender: all data sent, waiting for DONE or NACKs
    STATE_DONE,                   // transfer finished (either role), waiting for ENTER
    STATE_ERROR                   // something failed, message in status_msg
} AppState;
```

`typedef enum { ... } AppState;` does two things at once: it declares an enumeration
(a set of named integer constants, starting at 0 and incrementing by 1) and gives the
type a short name, so the code can write `AppState s` instead of `enum AppState s`.
The enumerators are used as the values of `ctx->state`, and the FSM logic is written
as comparisons against them.

The full set of transitions is described in [Section 3.4](#34-the-state-machines).

#### 2.1.5 `FileEntry`

```c
typedef struct {
    char name[256];   // file or folder name (no path)
    int  is_dir;      // 1 for directories, 0 for regular files and others
} FileEntry;
```

Size: 260 bytes. An array of these, of length `MAX_DIR_ENTRIES`, lives inside
`AppContext` and represents the content of the directory currently shown in the
browser.

#### 2.1.6 `AppContext` — the shared state object

`AppContext` is a large struct (**281,016 bytes**, measured with `sizeof`) that holds
the whole program state. It is grouped into logical sections. The table below lists
the fields that matter most; all of them are referred to by name in the rest of this
document.

| Group | Fields | Meaning |
|---|---|---|
| Control | `running`, `state`, `status_msg[1024]` | Main loop flag, current FSM state, text shown to the user. |
| Interface selection | `interface_list[10][IFNAMSIZ]`, `interface_count`, `current_selection`, `active_interface` | Discovered NICs, cursor position, chosen NIC. |
| Browser | `current_dir[4096]`, `dir_entries[1024]`, `entry_count`, `browser_sel`, `scroll_offset` | Folder being browsed and the cursor/scroll position in it. |
| Network | `sock_fd`, `my_mac[6]`, `target_mac[6]`, `sll` (a `sockaddr_ll`), `local_mtu`, `original_mtu`, `negotiated_mtu`, `neg_payload_size` | Raw socket, MAC addresses, destination address descriptor, MTUs, payload size per frame. |
| Transfer | `file_fd`, `total_bytes`, `processed_bytes`, `total_fragments`, `sequence`, `bitmap`, `file_map` | The file being read or written, its size, progress, next sequence number (sender), received-fragment bitmap (receiver), memory-mapped file (receiver). |
| Reliability | `last_control_ms`, `control_retries`, `last_data_ms`, `highest_seq`, `first_missing`, `sender_eof_seen`, `receiver_mode`, `last_nack_ms` | Timers and counters used for retries, timeouts and NACK pacing. |
| Warnings | `net_warning[256]` | Non-fatal message such as a small receive buffer. |
| Diagnostics | `dbg_*` fields | Counters and timings printed when the environment variable `RT_DEBUG_STATS` is set. Not used by the protocol. |
| Names | `target_path[4354]`, `temp_tar_path[4354]`, `original_filename[256]`, `is_dir_transfer` | Local path being written/read, temporary archive path, base name, folder flag. |

**Why one big struct?** The C language has no classes or methods. Passing twenty
separate parameters through every function would be unreadable. A single struct passed
as a pointer (`AppContext *ctx`) gives every function access to all the state while
keeping the call signature short. The trade-off is that any module can modify any
field; the design relies on discipline and on the state machine to keep changes
consistent.

**Sizes of the path buffers.** `target_path` and `temp_tar_path` are 4354 bytes:
4096 bytes for a full directory path (`PATH_MAX` on Linux) plus 258 bytes, enough for a
`/`, a 255-character name and the `"recv_"` / `"_transfer.tar"` affixes. The code formats
them with `snprintf`, which never writes past the buffer size.

---

### 2.2 `system_utils.h` / `system_utils.c` — clock, signals and safe `tar`

**Purpose.** Three small services that do not belong to any protocol module:

1. a millisecond clock;
2. a flag that tells the main loop "the user pressed Ctrl+C or the system sent SIGTERM";
3. a way to run `tar` without a shell.

#### 2.2.1 Declarations (`system_utils.h`)

```c
extern volatile sig_atomic_t g_shutdown_requested;

void handle_signal(int sig);
long long current_time_ms();
int execute_tar_safe(char *const args[]);
```

`extern` means "this variable is defined in some `.c` file; here is its type".
The definition lives in `system_utils.c`.

#### 2.2.2 The shutdown flag

```c
volatile sig_atomic_t g_shutdown_requested = 0;
```

* `sig_atomic_t` is an integer type that the C standard guarantees can be read and
  written in one indivisible step, even when a signal interrupts the program.
* `volatile` tells the compiler "this value can change at any moment (inside a signal
  handler), so do not cache it in a register". Without `volatile`, the optimiser could
  turn the loop `while (!g_shutdown_requested)` into an infinite loop.

#### 2.2.3 `void handle_signal(int sig)`

```c
void handle_signal(int sig) {
    (void)sig;                    // silence "unused parameter" warning
    g_shutdown_requested = 1;
}
```

* **Parameters.** `sig` is the signal number (for example `SIGINT` = 2). It is ignored.
* **Return value.** None.
* **What it does.** It sets the flag. Nothing else. A signal handler can run at almost
  any point in the program, so it must only do operations that are safe in that
  context. Setting a `sig_atomic_t` is one of the few guaranteed-safe operations.
* **How it is installed.** `main()` calls `signal(SIGINT, handle_signal)` and
  `signal(SIGTERM, handle_signal)`. The second argument is a **function pointer**: the
  address of `handle_signal`, which the kernel calls when the signal arrives.

#### 2.2.4 `long long current_time_ms()`

```c
long long current_time_ms() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (tv.tv_sec * 1000LL) + (tv.tv_usec / 1000);
}
```

* **Parameters.** None. (An empty parameter list in a C definition means "unspecified
  arguments"; `(void)` would be the strict form.)
* **Return value.** Milliseconds since the Unix epoch, as a 64-bit signed integer.
* **Arithmetic.** `tv_sec` is seconds, `tv_usec` is microseconds within the second.
  Seconds are multiplied by 1000 to become milliseconds; microseconds are divided by
  1000 (integer division truncates) to become milliseconds. The `LL` suffix makes the
  constant `long long`, so the multiplication does not overflow a 32-bit `int`.
* **Caveat.** `gettimeofday` reads the *wall clock*, which can jump when NTP adjusts
  the system time. The protocol uses differences between timestamps for timeouts, so
  a backward jump could briefly confuse the timers. `clock_gettime(CLOCK_MONOTONIC)`
  would be the more robust choice (see Section 5.5).

#### 2.2.5 `int execute_tar_safe(char *const args[])`

```c
int execute_tar_safe(char *const args[]);
```

* **Parameters.** `args` is a `NULL`-terminated array of strings: the program name
  followed by its arguments. Example: `{"tar", "-cf", "./x.tar", "-C", dir, "--", name, NULL}`.
  `char *const args[]` means "an array of pointers to char that cannot be re-pointed";
  the strings themselves are not const.
* **Return value.** The `tar` process exit status (0 means success, 1–255 means an
  error reported by tar), `127` is returned by the child if `execvp` fails, and `-1`
  if `fork()` itself failed or the child was killed by a signal.

The implementation is the classic POSIX pattern:

```c
pid_t pid = fork();
if (pid == 0) {                  // child
    execvp("tar", args);         // replace this process image with tar
    exit(127);                   // reached only if execvp failed
} else if (pid > 0) {            // parent
    int status;
    waitpid(pid, &status, 0);    // block until the child ends
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
return -1;                       // fork failed
```

**Why not `system()`?** `system("tar -cf out.tar " + name)` passes the string to
`/bin/sh`, which interprets `;`, `$()`, backticks and so on. A folder named
`a; rm -rf ~` would execute the `rm`. In this version the arguments are passed
directly to the kernel through `execvp`'s argument vector, so no shell parsing takes
place. (The file name is still a fully trusted local string here; the protection is
against accidental or malicious *names*, not against a compromised local user.)

**Arguments that `tar` itself could misread.** Skipping the shell is not enough, because
`tar` interprets its own arguments. GNU `tar` treats an archive called `a:b.tar` as the file
`b.tar` on the remote host `a`, so both engines pass the archive with a leading `./`. The
sender also puts `--` before the folder name, so a folder called `-x` is not read as an option.

**Why `fork` + `exec` and not a library?** `tar` is a separate program with its own
file formats. Calling it is simpler and more maintainable than reimplementing archive
creation in C.

---

### 2.3 `network_core.h` / `network_core.c` — interfaces, raw socket, MTU

**Purpose.** Everything that touches the network card configuration:

* list the Ethernet interfaces that can carry our frames;
* open the `AF_PACKET` raw socket on the chosen interface;
* read the interface's MAC address and index;
* try to raise the MTU to 9000 (jumbo frames);
* enlarge the socket buffers.

#### 2.3.1 `void discover_interfaces(AppContext *ctx)`

* **Parameters.** `ctx` — the global state. The function writes `ctx->interface_list`
  and `ctx->interface_count`.
* **Return value.** None.
* **Algorithm.**
  1. `getifaddrs(&ifaddr)` returns a *linked list* of interface addresses. Each node is
     a `struct ifaddrs` with a `next` pointer. The `for` loop walks the list with
     `ifa = ifa->ifa_next`.
  2. Only nodes whose `ifa_addr->sa_family == AF_PACKET` are interfaces at the link
     layer (each physical interface appears once with a MAC address).
  3. The loopback `lo` is skipped.
  4. The program tests for the file `/sys/class/net/<name>/wireless` with `access()`.
     If it exists the interface is Wi-Fi and is skipped. The README explains why:
     injecting custom frames into 802.11 usually needs monitor mode.
  5. The name is copied into the fixed array `interface_list[n]` with `strncpy` (at
     most `IFNAMSIZ - 1 = 15` characters, the rest of the 16-byte buffer stays zeroed
     because `main()` cleared the whole `AppContext`).
  6. `freeifaddrs(ifaddr)` releases the list. Forgetting this would leak memory.
* **Limit.** At most 10 interfaces are stored (`interface_count < 10`), matching the
  size of `interface_list`.

#### 2.3.2 `int setup_network(AppContext *ctx)`

* **Parameters.** `ctx` — `ctx->active_interface` must already contain the chosen name.
* **Return value.**

| Value | Meaning |
|---|---|
| `0` | Success: socket open, bound, MAC and MTU known. |
| `-1` | `socket()` failed (usually: not root and no `CAP_NET_RAW`). |
| `-2` | `SIOCGIFINDEX` failed: no interface with that name. |
| `-3` | `SIOCGIFHWADDR` failed: could not read the MAC address. |
| `-4` | `bind()` failed. |

  On every failure `ctx->sock_fd` is left at `-1`. The rest of the program relies on
  this to know that no usable network is available.

* **Step by step.**

  1. **Open the raw socket.**
     ```c
     ctx->sock_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
     ```
     `AF_PACKET` means "deliver link-layer frames". `SOCK_RAW` means "I supply the
     complete frame including the Ethernet header". `ETH_P_ALL` (`0x0003`) means
     "every EtherType". The value is converted with `htons` because protocol numbers
     in the kernel API are big-endian.

  2. **`PACKET_QDISC_BYPASS`.** Sends frames directly to the driver instead of through
     the kernel's traffic-control queue (qdisc). Less latency and CPU, at the cost of
     losing `tc` shaping on this socket. The return value of `setsockopt` is not
     checked.

  3. **`PACKET_IGNORE_OUTGOING` (value 23).** Without it, a raw socket also receives a
     copy of every frame the host transmits. The sender would then read back its own
     burst of data frames on every tick. The macro is defined locally because older
     headers do not declare it.

  4. **Socket buffers.**
     ```c
     int buf_size = 32 * 1024 * 1024;
     if (setsockopt(..., SO_RCVBUFFORCE, ...) < 0)
         setsockopt(..., SO_RCVBUF, ...);
     ```
     The receive buffer is the queue where the kernel keeps frames the application has
     not read yet. `SO_RCVBUFFORCE` ignores the system limit `net.core.rmem_max` but
     requires `CAP_NET_ADMIN`. The program tries it first and falls back to the normal
     `SO_RCVBUF`, which is silently capped by `rmem_max`. The effective value is then
     read back with `getsockopt`; if it is below 4 MB, a human-readable warning is
     stored in `ctx->net_warning` and shown on the dashboard.

  5. **Interface index.** `ioctl(sock_fd, SIOCGIFINDEX, &ifr)` fills `ifr.ifr_ifindex`,
     the kernel's numeric id for the interface. `ifr` is a `struct ifreq`, a
     general-purpose structure for interface `ioctl`s whose first field is the name.

  6. **MAC address.** `SIOCGIFHWADDR` writes a `sockaddr` whose `sa_data` holds the six
     MAC bytes. `memcpy(ctx->my_mac, ifr.ifr_hwaddr.sa_data, 6)` copies them out.

  7. **Original and jumbo MTU.** `SIOCGIFMTU` reads the current MTU, saved in
     `original_mtu` so that it can be restored at exit. `SIOCSIFMTU` then tries to set
     9000. On success `local_mtu = 9000`; otherwise `local_mtu` keeps the original
     value. Changing the MTU requires `CAP_NET_ADMIN`, so without it the program simply
     runs with normal frames.

  8. **Bind.** `bind(sock_fd, &ctx->sll, ...)` attaches the socket to the interface
     index. `ctx->sll` is a `struct sockaddr_ll` (20 bytes, measured): the link-layer
     address structure. Its `sll_ifindex` selects the interface; its `sll_halen` and
     `sll_addr` (the destination MAC) are left zero here, because the destination is
     written inside every frame instead. After `bind`, the same `sll` is passed as the
     destination of every `sendto`/`sendmmsg`, which is how the kernel knows which
     interface to transmit on.

* **Failure cleanup.** Errors after step 1 go through the helper
  `static int setup_fail(AppContext *ctx, int code)`, which closes the socket, sets
  `sock_fd = -1` and returns `code`. If `bind` fails, the MTU has already been changed,
  so the original value is first restored with `SIOCSIFMTU` (the exit cleanup can only
  restore it through an open socket).

---

### 2.4 `file_browser.h` / `file_browser.c` — directory listing

**Purpose.** Fill `ctx->dir_entries` with the content of `ctx->current_dir`, with
directories first and `..` always at the top.

#### 2.4.1 `static int compare_entries(const void *a, const void *b)`

* **Purpose.** Comparison function for `qsort`. It is `static` because only this file
  needs it (internal linkage: the name is invisible to other files).
* **Parameters.** Two `const void *` pointers. `void *` is C's generic pointer type;
  `qsort` cannot know what it sorts, so it passes raw addresses. The function casts
  them back to `FileEntry *`. This cast is safe only because `qsort` is called with
  `sizeof(FileEntry)` as the element size.
* **Return value.** Negative if `a` must come before `b`, zero if equal, positive if
  `a` must come after `b` (the contract of every C comparison function).
* **Rules, in order.**
  1. `".."` always comes first.
  2. Directories come before files.
  3. Otherwise, case-insensitive alphabetical order (`strcasecmp`).

#### 2.4.2 `void load_directory(AppContext *ctx)`

* **Parameters.** `ctx` — reads `ctx->current_dir`, writes `ctx->dir_entries`,
  `ctx->entry_count`.
* **Return value.** None. On error (directory not readable) the list is simply left
  empty.
* **Algorithm.**
  1. `scandir(ctx->current_dir, &namelist, NULL, alphasort)` opens the directory,
     reads all entries and returns them as an array of `struct dirent *` allocated by
     the library. `&namelist` is the address of a `struct dirent **` variable: the
     function writes the new array's address through it (an *out parameter*). The
     return value `n` is the number of entries, or `-1` on error.
  2. The loop copies each entry name into `dir_entries[entry_count].name` (`snprintf`
     bounded to 256 bytes) and skips `"."`.
  3. The type is determined with `stat()` on the full path, which follows symbolic
     links. If `stat` fails (for example a broken link), the function falls back to the
     `d_type` value that `scandir` already provides (`DT_DIR`).
  4. Each library-allocated entry is `free`d inside the loop. If the list reaches
     `MAX_DIR_ENTRIES`, the remaining entries are freed in a second loop before `break`.
     Without this, the library's allocations would leak.
  5. `free(namelist)` releases the array itself.
  6. `qsort` sorts the copied `FileEntry` array with the comparator above.

* **Pointer arithmetic example.** `ctx->dir_entries[ctx->entry_count]` is internally
  `*(ctx->dir_entries + entry_count)`: the base address plus `entry_count` times
  `sizeof(FileEntry)` (260 bytes).

---

### 2.5 `ui_render.h` / `ui_render.c` — ncurses screen

**Purpose.** Terminal user interface. It contains no protocol logic. It turns the
current `AppContext` into characters on screen.

**ncurses in one paragraph.** ncurses is a library that controls the terminal: it
keeps an in-memory image of the screen (the *stdscr* window), lets the program write
text at coordinates, and sends only the differences to the real terminal when
`refresh()` is called. Its functions such as `mvprintw(row, col, ...)` are
"move-then-print". Attributes such as `A_REVERSE` (inverse video) are switched on and
off with `attron`/`attroff`.

#### 2.5.1 `void init_tui(void)`

Calls, in order:

| Call | Effect |
|---|---|
| `initscr()` | Switch the terminal into ncurses mode, allocate `stdscr`. |
| `cbreak()` | Deliver each key immediately (no waiting for Enter). |
| `noecho()` | Do not print typed characters. |
| `keypad(stdscr, TRUE)` | Translate arrow keys into `KEY_UP`, `KEY_DOWN`, ... constants. |
| `nodelay(stdscr, TRUE)` | `getch()` returns `ERR` immediately when no key is waiting. This is what makes the main loop non-blocking. |
| `curs_set(0)` | Hide the cursor. |

#### 2.5.2 `void cleanup_tui(void)`

`endwin()` restores the terminal to its original mode. It must always be called, or the
user's shell is left in a broken state (no echo, no line editing). It is called once at
the end of `main()`.

#### 2.5.3 `void draw_interface(AppContext *ctx)`

* **Parameters.** `ctx` — read-only in practice.
* **Return value.** None.
* **Structure.** `erase()` clears the off-screen image, `box()` draws the border, then
  the function branches on the state:

| State group | What is drawn |
|---|---|
| `STATE_SELECT_INTERFACE` | The list of interfaces, the selected one in reverse video with a `>` marker. |
| `STATE_BROWSE_FILES` | Current directory, key help, and up to 10 visible entries starting at `scroll_offset`. |
| Everything else | Active interface and MTU, the status message, MAC addresses, and during transfers a progress bar. |

* **Progress bar arithmetic.** `filled = processed_bytes * 40 / total_bytes` is the
  number of `#` characters. The multiplication happens before the division to keep
  precision. The `total_bytes > 0` test avoids a division by zero for empty files.
  The percentage uses the same pattern with a factor of 100.
* **Scrolling window.** `for (i = 0; i < 10 && scroll_offset + i < entry_count; i++)`
  draws at most ten rows and never reads past the end of the list.
* **Refresh.** `refresh()` at the end pushes the off-screen image to the terminal.

---

### 2.6 `sender_engine.h` / `sender_engine.c` — the sender

**Purpose.** Implements everything the sending side does: the handshake (PING),
the high-speed transmission loop, the answering of NACKs and the completion check.

**Public interface.** Only two functions are visible to other files:
`sender_engine_init()` and `sender_engine_tick()`. All other functions are `static`.

#### 2.6.1 Internal wire structure: `struct tx_header`

```c
struct tx_header {
    unsigned char dest_mac[6];
    unsigned char src_mac[6];
    unsigned short ether_type;
    struct file_meta meta;
} __attribute__((packed));          // 22 bytes, identical to the first 22 bytes of custom_frame
```

This is the **header only** (22 bytes), without the 8950-byte payload. The sender keeps
one of these per frame in `tx_hdrs[]` and then tells the kernel "send this header,
followed by that payload" through a *scatter-gather* list (see 2.6.2). Since the
payload never needs to be copied into a frame-sized buffer, the 9 KB per-frame
`memset` and `memcpy` of a naive implementation are avoided.

#### 2.6.2 Static transmission buffers

```c
static struct mmsghdr tx_msgs[BATCH_SIZE];           // 256 x 64 B  = 16,384 B
static struct iovec   tx_iov[BATCH_SIZE * 2];        // 512 x 16 B  =  8,192 B
static struct tx_header tx_hdrs[BATCH_SIZE];         // 256 x 22 B  =  5,632 B
static unsigned char staging_buf[BATCH_SIZE * MAX_JUMBO_PAYLOAD]; // 256 x 8950 = 2,291,200 B
```

* **`static` at file scope** gives the variables *internal linkage* (invisible outside
  this `.c`) and *static storage duration* (they exist for the whole program, in the
  `.bss` memory segment, initialised to zero). Nothing is allocated at run time.
* **`struct mmsghdr`** is the message descriptor for `sendmmsg`: a `struct msghdr`
  (destination address, scatter-gather list, ...) plus a field for the number of bytes
  sent. One `sendmmsg` call can submit up to 256 of them.
* **`struct iovec`** (I/O vector) is `{void *iov_base; size_t iov_len;}`: one contiguous
  memory region. Two of them describe one frame: index `2*i` is the header, `2*i+1` is
  the payload. The kernel gathers the two regions into a single frame.
* **`staging_buf`** holds the payloads of one batch, read from the file with a single
  `pread`. Payload `i` starts at `staging_buf + i * neg_payload_size`: this is pointer
  arithmetic in bytes (a `unsigned char *` advances one byte per step).

#### 2.6.3 `void sender_engine_init(void)`

Zeroes all four buffers with `memset`. It is called once from `main()`. The buffers are
already zero-initialised by `static` storage, so this call is defensive; it guarantees
a known state even if the function were called again.

#### 2.6.4 `static void send_ping(AppContext *ctx)`

* **Purpose.** Broadcast the transfer metadata so that any receiver on the segment can
  answer.
* **Frame built.**
  * `dest_mac` = `FF:FF:FF:FF:FF:FF` (broadcast);
  * `src_mac` = our MAC;
  * `ether_type` = `0x88B5` in network order;
  * `meta.opcode` = `OP_PING`;
  * payload = a `struct handshake_info` containing the file size (`raw_hton64`), our
    MTU (`htons`), the folder flag and the file name.
* **Pointer detail.** `memcpy(ping.payload, &hi, sizeof(struct handshake_info))` copies
  267 bytes of a local struct into the byte array at offset 22 of the frame.
* **Transmission.** `sendto` on the raw socket with `ctx->sll`. The length passed is
  `MIN_FRAME_LEN + sizeof(handshake_info)`, so the `custom_frame`'s unused tail is not
  sent.

#### 2.6.5 `static void send_done_request(AppContext *ctx)`

Sends an `OP_DONE_REQ` (header only, `MIN_FRAME_LEN` = 22 bytes) to the locked-on
receiver MAC. It is used when the receiver has been silent for one second while the
sender waits for the completion acknowledgement.

#### 2.6.6 Constants

| Constant | Value | Purpose |
|---|---|---|
| `TX_FRAMES_PER_TICK` | `256` | Maximum number of new data frames sent per tick: one full batch (see 3.5). |
| `RETX_BUDGET_PER_TICK` | `1024` | Maximum number of retransmitted frames answered per tick. |

These two numbers trade throughput against responsiveness. A tick that sends too much
delays the UI and the NACK processing; a tick that sends too little wastes the link.

#### 2.6.7 `static int retransmit_fragments(AppContext *ctx, const uint32_t *net_seqs, uint16_t count, int budget)`

* **Purpose.** Re-send the fragments named in a NACK.
* **Parameters.**
  * `ctx` — file descriptor, MAC addresses, sizes.
  * `net_seqs` — array of `count` sequence numbers in **network byte order**. `const`
    promises the function will not change the array.
  * `count` — how many entries are valid (at most 349).
  * `budget` — maximum number of frames this call may build.
* **Return value.** The number of frames **built and handed to `sendmmsg`**. Note
  that this is not the number the kernel accepted (see Section 5.6, item 4).
* **Algorithm.** The outer loop walks the NACK list in slices of at most `BATCH_SIZE`
  entries (`base` advances by `want`). For each sequence number:
  1. `ntohl` converts it to host order.
  2. Bounds check: `seq` must be in `[1, total_fragments]`; the sender never trusts the
     wire.
  3. Stale check: `seq >= ctx->sequence` means the fragment has not been sent yet in the
     forward pass, so the NACK is premature and is ignored.
  4. `pread` reads that fragment's bytes from the file at offset `(seq - 1) * payload`.
     This is pointer-free positioned I/O: the file offset is passed as a number.
  5. The header fields are filled, `is_eof` is set for the last fragment, and the two
     iovecs are pointed at the header and at the payload in `staging_buf`.
  6. After the slice is built, one `sendmmsg` submits all frames.
* **Why it re-reads the file.** Keeping every frame in memory would require gigabytes
  of RAM. Re-reading from the page cache is fast and bounded.

#### 2.6.8 `static int drain_control(AppContext *ctx, int budget)`

* **Purpose.** Read the control and recovery frames waiting in the socket (NACKs and
  `OP_DONE`), answer NACKs, and report whether `OP_DONE` has arrived.
* **Parameters.** `ctx`, and `budget` — the frames-per-call limit passed to
  `retransmit_fragments`.
* **Return value.** `1` if an `OP_DONE` frame was read during this call, otherwise `0`.
* **Loop.** At most 256 `recvfrom` calls per invocation. Each reads one frame into a
  local 64 KB buffer:
  * frames shorter than `MIN_FRAME_LEN` or with a different EtherType are skipped;
  * an `OP_NACK` is validated (`count` clamped to 349, buffer length checked), its
    sequence list is copied into an aligned local array `seqs[349]` (because the
    packed structure may be misaligned, and a direct cast read would be undefined
    behaviour on strict architectures), and then answered with `retransmit_fragments`
    as long as the budget allows;
  * an `OP_DONE` sets `done = 1`.
* **Budget exhaustion (the fafba04 fix).** When a NACK arrives and `used >= budget`,
  the function `break`s out of the loop. The remaining frames stay in the kernel queue
  and are processed at the next tick (immediately while transferring, about 16 ms later in
  `WAITING_NACK`). Before this fix, the loop kept
  reading and discarding NACKs, which made the receiver wait a full 200 ms NACK round
  for each lost batch.
  **Precise behaviour:** `recvfrom` removes the frame from the queue *before* the
  program knows its opcode. So the single NACK that triggers the `break` is read and
  dropped. The NACK processed just before it can also be cut short when the remaining
  budget is smaller than its list (1024 = 349 + 349 + 326). The receiver re-requests
  those holes in its next 200 ms round. Checking `used >= budget` *before* each
  `recvfrom` would avoid losing the whole frame (see Section 5.6, item 10).
* **Note on `break` vs `continue`.** `continue` skips to the next frame in the loop;
  `break` ends the loop. The fix needed `break`, because `continue` would consume the
  next NACK too.

#### 2.6.9 `void sender_engine_tick(AppContext *ctx)`

The heart of the sender. It is called once per main-loop iteration and performs at most
one state step. The branches are described in detail in Section 3.5. Briefly:

| State | Action in one tick |
|---|---|
| `STATE_SENDER_ARCHIVING` | Waits 3 ticks for the UI to show a message, then runs `tar`, opens the archive and computes its size. |
| `STATE_SENDER_SENDING_PING` | Sends the PING, moves to `WAITING_PONG`. |
| `STATE_SENDER_WAITING_PONG` | Drains the socket looking for a PONG; retransmits the PING every 500 ms; gives up after 20 retries. |
| `STATE_SENDER_TRANSFERRING` | Sends up to 256 data frames (one `pread` and one `sendmmsg` per batch of 256), then drains control frames. Gives up after 30 s without progress. |
| `STATE_SENDER_WAITING_NACK` | Drains control frames; moves to `DONE` on `OP_DONE`; sends `OP_DONE_REQ` every second of silence. |

Three details worth noting:

* **The stall timeout.** `last_control_ms` is set when the PONG starts the transfer and
  refreshed every time `sendmmsg` accepts at least one frame. If it becomes 30 s old
  (interface down, link without carrier), the state moves to `STATE_ERROR` ("cannot send
  on <interface>"). The code does not inspect `errno`, so the timeout covers any
  persistent refusal, including a repeated `ENOBUFS`. Incoming NACKs also refresh the
  field (in `drain_control`), so while a receiver is still sending them the timeout
  starts from the last NACK.
* **The `static int skipped_frames` counter in the archiving branch** is a function-local
  static: its value persists between calls, but its name is invisible outside the
  function. It is used as a crude delay counter.
* **`strdup` + `dirname` + `basename`.** `dirname()` and `basename()` may modify the
  string they receive, so the code duplicates the path twice (`p1` and `p2`), one for
  each call, and frees both at the end.

---

### 2.7 `receiver_engine.h` / `receiver_engine.c` — the receiver

**Purpose.** Accept a transfer, write the incoming fragments into a memory-mapped file,
track which fragments are present, ask for the missing ones, announce completion, and
extract folders when needed.

**Public interface.** `receiver_engine_init()` and `receiver_engine_tick()`.

#### 2.7.1 Static reception buffers

```c
static struct mmsghdr rx_msgs[BATCH_SIZE];          // 256 x 64 B   = 16,384 B
static struct iovec   rx_iov[BATCH_SIZE];           // 256 x 16 B   =  4,096 B
static struct custom_frame rx_frames[BATCH_SIZE];   // 256 x 8972 B = 2,296,832 B
static struct sockaddr_ll remote_sll_arr[BATCH_SIZE]; // 256 x 20 B = 5,120 B
```

* `rx_frames[i]` is the slot where the kernel writes frame `i` of a `recvmmsg` batch.
* `remote_sll_arr[i]` receives the link-layer source address of frame `i`. It is needed
  to reply to the sender's address with `send_pong` (the replies go to the same
  interface).
* `receiver_engine_init()` wires these together: `rx_iov[i].iov_base = &rx_frames[i]`
  makes the kernel write into that frame, and `rx_msgs[i].msg_hdr.msg_name` points to
  `remote_sll_arr[i]`.

#### 2.7.2 Constants

| Constant | Value | Purpose |
|---|---|---|
| `RX_BATCH_BUDGET` | `64` | Maximum number of `recvmmsg` calls per tick. With 256 frames per call, one tick reads at most 16,384 frames. |
| `NACK_TAIL_PROBE` | `512` | When the sender is silent for one second, the NACK scan looks this many fragments beyond the highest one received, to recover a lost final fragment. |

#### 2.7.3 `void receiver_engine_init(void)`

Zeroes the buffers and wires the `iovec` and `mmsghdr` descriptors together (see 2.7.1).
Because the descriptors point at fixed addresses, the wiring is done once and never
changed; each `recvmmsg` call reuses it.

#### 2.7.4 `static void send_done(AppContext *ctx)`

Builds an `OP_DONE` header-only frame addressed to `target_mac` and sends it. Called
when the bitmap is complete (or, for an empty file, right after the PONG), and again
whenever an `OP_DONE_REQ` arrives after the transfer has finished.

#### 2.7.5 `static void sanitize_filename(const char *in, char *out, size_t out_size)`

* **Purpose.** The file name comes from the network and must not be trusted. This
  function copies it to `out` while replacing `/`, `\` and control characters
  (codes below 32) with `_`. This prevents a peer from writing `../../etc/passwd` or
  similar.
* **Parameters.** `in` — source string (read-only), `out` — destination buffer,
  `out_size` — its capacity.
* **Loop condition.** `in[i] != '\0' && j < out_size - 1`. The second test guarantees
  the output never exceeds `out_size - 1` characters, leaving room for the terminating
  NUL. Since every input character is copied (no skipping), at most `out_size - 1`
  input characters are read as well, so the read stays inside the 256-byte
  `handshake_info.filename` field even if the sender did not terminate it.
* **Fallback.** An empty name, `"."` or `".."` becomes `"unnamed"`.

**Companion: `static int ping_matches_transfer(const AppContext *ctx, const struct handshake_info *hi)`.**
Returns non-zero if a PING describes the transfer already accepted: same size, same
`is_dir` flag and same file name. The name from the wire is first passed through
`sanitize_filename` into a local buffer, because `original_filename` holds the sanitized
form; comparing the raw name would never match a name containing `\` or control
characters.

#### 2.7.6 `static void send_pong(AppContext *ctx, const struct sockaddr_ll *to, socklen_t tolen)`

Sends a PONG to the sender that just announced itself. It carries the negotiated MTU
and the total number of fragments (`htons`, `htonl`). `to` and `tolen` describe the
destination address; `const` means the function does not modify the address structure.

#### 2.7.7 `void receiver_engine_tick(AppContext *ctx)`

The most complex function in the project. It implements four phases, executed in the
same tick in this order:

1. **Stall detector** (statistics only). It records the gap between consecutive
   receive ticks in `dbg_max_tick_gap_ms`.
2. **Data drain.** A bounded loop of `recvmmsg` calls. Each frame is parsed according
   to the current state (see below).
3. **NACK generation.** If the transfer is still running and 200 ms have passed since
   the last round, the bitmap is scanned and a NACK is sent for up to 5000 missing
   fragments.
4. **DONE responder and extraction.** If the transfer is finished, `OP_DONE_REQ`
   frames (and, for an empty file, a repeated PING) are answered; if a folder was
   received, `tar` is run to extract it.

**Phase 2 in detail — how one frame is processed.**

| Current state | Frame | Action |
|---|---|---|
| `WAITING_PING` | `OP_PING` | Parse `handshake_info`; compute `negotiated_mtu = min(sender, local)`; `neg_payload_size = mtu - 8` capped at 8950; compute `total_fragments = ceil(total_bytes / payload)` in 64 bits and reject the PING (`STATE_ERROR`, "announced file is too large") if it is `>= UINT32_MAX`; set `first_missing = 1`; allocate `bitmap` with `calloc(total_fragments + 1)`; create the target file and reserve its blocks with `posix_fallocate`; `mmap` it; send PONG; enter `RECEIVING`. Empty file: create it, send PONG and DONE, enter `DONE` directly. |
| `RECEIVING` | `OP_PING` (duplicate) | If `ping_matches_transfer` is true, re-send the PONG. This handles the case where the first PONG was lost. |
| `RECEIVING` | `OP_DATA` | Validate sequence number and size; skip duplicates via the bitmap; `memcpy` the payload into the mapping at `file_map + (seq-1)*payload`; set `bitmap[seq] = 1`; update counters; if all bytes are present, send `OP_DONE`, unmap, close, and move to `DONE` or `EXTRACTING`. |

**Why the fragment count is computed this way.** `total_bytes` is untrusted and sizes
both the bitmap and the 32-bit sequence space. The code computes
`total_bytes / payload + (total_bytes % payload != 0)`, which cannot wrap, unlike
`(total_bytes + payload - 1) / payload`. A count of `UINT32_MAX` is also refused, because
`total_fragments + 1` would wrap to zero in the `calloc` call.

Two important details:

* **The loop re-checks the state.** `while ((state == WAITING_PING || state == RECEIVING) && budget-- > 0)`
  allows a PING to switch the state to `RECEIVING` in the middle of a batch, and a
  completed file to leave the loop immediately.
* **Pointer arithmetic for the write.** `ctx->file_map + offset` is the base address of
  the mapping advanced by `offset` bytes (`file_map` is a `uint8_t *`, so the step is
  one byte). `memcpy` then writes the payload exactly at its place in the file.

**Phase 3 in detail — NACK generation.**

```c
if (now - ctx->last_nack_ms >= 200) {
    // advance first_missing past the fragments already received
    // scan bitmap[first_missing .. scan_end], collect up to 5000 zero entries,
    // send them in NACK frames of at most 349 entries each
}
```

* `first_missing` is a *low-water mark*: every fragment below it has arrived. Before each
  round it advances while `bitmap[first_missing] != 0`, and the scan starts there. The
  already received prefix is therefore walked only once per transfer, so the socket is
  not left undrained by a rescan that grows with the file size.
* `scan_end` is `total_fragments` once the sender has signalled EOF (`sender_eof_seen`).
  Before that, it is `highest_seq`: fragments above the highest one received are
  presumed not yet sent. After one second of silence, `NACK_TAIL_PROBE` extra
  fragments are included to recover a lost tail.
* Every 349 entries, a NACK frame is sent and `usleep(50)` pauses for 50 microseconds
  so the sender is not flooded.
* If no fragment is missing, a previous "Recovering..." message is replaced with
  "Receiving data...".

**Phase 3 also contains the deadlock guard.** If 30 seconds pass without any `OP_DATA`
frame, the receiver deletes the partial file, frees its resources and goes to
`STATE_ERROR`. A partial file with holes would be corrupt, so it is discarded.

**Phase 4 in detail.**

* In `DONE`, every `OP_DONE_REQ` is answered with `send_done`. Each frame is read with
  `recvfrom`, which also returns the source address, and the loop stops at the first
  `EAGAIN`-type error (no more data).
* An empty file completes on the first PING, so if that PONG is lost the sender keeps
  pinging a receiver that is already in `DONE`. Such a PING is answered with `send_pong`
  followed by `send_done`, only if `total_bytes == 0`, the source MAC equals
  `target_mac` and `ping_matches_transfer` is true. For non-empty files a repeated PING
  is ignored: it is a new transfer, and confirming it would make the sender report
  success for data that was never stored.
* In `EXTRACTING`, the code creates `recv_<name>/` with `mkdir`, runs
  `tar -xf ./<archive> -C recv_<name>/ --strip-components=1`, removes the archive and
  moves to `DONE`. The `--strip-components=1` option removes the top-level folder
  name stored in the archive, so the contents land directly inside `recv_<name>/`.

---

### 2.8 `main.c` — entry point, input routing, main loop

**Purpose.** Initialise everything, translate key presses into state changes, drive
both engines and the screen, and clean up at exit. It owns the only global `AppContext`
instance.

#### 2.8.1 Global

```c
AppContext ctx;     // the single global instance; other modules receive it as a parameter
```

The definition is in `main.c`, and every other module receives `ctx` as an argument.
Only `main.c` refers to it by name.

#### 2.8.2 `static void reset_transfer_context(AppContext *ctx)`

* **Purpose.** Return the transfer-related fields to their initial values, so that the
  next transfer starts clean. It is called when the user acknowledges `DONE` or `ERROR`.
* **Effects.** Frees `bitmap`, closes `file_fd`, unmaps `file_map`, deletes the temporary
  archive if one exists, clears paths and counters (`first_missing` goes back to 1), and
  sets `state = STATE_IDLE`.
* **Important detail.** `munmap(file_map, total_bytes)` must receive the same length
  that was used with `mmap`; that is why `total_bytes` is reset only after unmapping.
  This is also why the function checks `file_map != MAP_FAILED`: `MAP_FAILED` is the
  special value `(void *)-1` returned on failure.

#### 2.8.3 `static void handle_user_input(int ch)`

* **Parameters.** `ch` — the key code from `getch()`. Printable keys are their ASCII
  values (`'q'` is 113); special keys are constants such as `KEY_UP`, `KEY_ENTER`.
* **Return value.** None.
* **Routing.** A `q` anywhere ends the program. Otherwise the function branches on
  `ctx->state` and handles only the keys meaningful in that state.

| State | Keys | Effect |
|---|---|---|
| `SELECT_INTERFACE` | `j`/`k`/arrows | Move the cursor. |
| `SELECT_INTERFACE` | Enter | Copy the name into `active_interface`, call `setup_network`, go to `IDLE` or `ERROR`. |
| `IDLE` | `r` | Go to `WAITING_PING` (listen). |
| `IDLE` | `i` | Load the current directory and go to `BROWSE_FILES`. |
| `BROWSE_FILES` | `j`/`k`/arrows | Move the browser cursor. |
| `BROWSE_FILES` | Enter on a directory | Change `current_dir` to the resolved path and reload. |
| `BROWSE_FILES` | Enter on a file, `s` on a file or folder | Store the full path and file name; for a file, open it and read its size, then go to `SENDING_PING`. For a folder, go to `ARCHIVING`. |
| `BROWSE_FILES` | `ESC`, `b` | Return to `IDLE`. |
| `DONE` / `ERROR` | Enter, `r`, `i` | `reset_transfer_context`; if `sock_fd < 0` (network setup failed), go to `SELECT_INTERFACE` instead of `IDLE`. |

* **`realpath`** resolves `..` and symbolic links in the new directory path, so that
  the displayed path is canonical.
* **`basename` on a copy.** `basename()` may modify its argument, so it is applied to
  `strdup(target_path)` and the result is copied into `original_filename`.
* **Browser scrolling.** After each key the code keeps `browser_sel` inside the visible
  window `[scroll_offset, scroll_offset + 9]`.

#### 2.8.4 `int main()`

`main` follows a fixed five-step structure.

```c
int main() {
    // 1. initialise the global context
    memset(&ctx, 0, sizeof(AppContext));
    ctx.running = 1;  ctx.state = STATE_SELECT_INTERFACE;  ctx.file_fd = -1;
    ctx.sock_fd = -1;
    ctx.local_mtu = 1500;  ctx.original_mtu = 1500;  ctx.negotiated_mtu = 1500;
    ctx.neg_payload_size = 1400;

    // 2. signals and current directory
    signal(SIGINT, handle_signal);  signal(SIGTERM, handle_signal);
    getcwd(ctx.current_dir, sizeof(ctx.current_dir));

    // 3. subsystems
    sender_engine_init();  receiver_engine_init();  init_tui();  discover_interfaces(&ctx);

    // 4. main loop
    while (ctx.running && !g_shutdown_requested) { ... }

    // 5. global cleanup
    ...
}
```

* **Why `file_fd = -1` and `sock_fd = -1`?** The POSIX convention is that a file descriptor of `-1` means
  "none". Initialising it to `-1` (not `0`, which is a valid descriptor: standard input)
  lets the cleanup code test `if (ctx.file_fd >= 0)`. The same holds for the socket.
* **`neg_payload_size = 1400`** is a safe default before any negotiation takes place.

**The main loop, one iteration:**

| Order | Call | Why this order |
|---|---|---|
| a | `getch()` then `handle_user_input` | React to the key first, so a state change takes effect in the same iteration. |
| b | `sender_engine_tick(&ctx)` | Does nothing unless a sender state is active. |
| c | `receiver_engine_tick(&ctx)` | Does nothing unless a receiver state is active. |
| d | `draw_interface(&ctx)` if at least 16 ms have passed | About 60 frames per second. |
| e | `usleep(16000)` unless `TRANSFERRING` or `RECEIVING` | Give the CPU back when the link is idle; do not sleep while data must be pumped as fast as possible. |

**Cleanup (step 5).** Runs when the loop ends normally (`q` key or signal). It:

1. unlinks the temporary archive if one is pending;
2. restores the original MTU if it was changed (`SIOCSIFMTU`);
3. unmaps the file, closes the file descriptor, closes the socket, frees the bitmap;
4. prints the `RT_STATS` line if `RT_DEBUG_STATS` is set;
5. calls `cleanup_tui()` (`endwin`), which restores the terminal.

Because the `RT_STATS` line is printed before `endwin`, it lands on the ncurses screen and
usually disappears with it. Redirect stderr to read it (see Appendix B).

---

## 3. Execution Flow (Call Graph and Lifecycle)

### 3.1 Start-up, step by step

1. **Process start.** The C runtime initialises the static storage (`ctx`, the
   static buffers in the engines, which are all zero) and calls `main()`.
2. **`memset(&ctx, 0, sizeof ctx)`** clears 281 KB of state; then the defaults are set.
3. **Signal handlers installed.** `SIGINT` (Ctrl+C) and `SIGTERM` set the shutdown flag.
4. **Current directory captured** with `getcwd`; the browser starts there.
5. **Engines initialised.** `sender_engine_init()` and `receiver_engine_init()` wire up
   their buffers.
6. **ncurses started.** `init_tui()` switches the terminal to full-screen mode.
7. **Interfaces discovered.** `discover_interfaces()` fills the selection list.
8. **Event loop starts** in state `STATE_SELECT_INTERFACE`. The screen shows the list.

### 3.2 Choosing an interface and starting a role

```text
SELECT_INTERFACE --Enter--> setup_network()
    ok   -> IDLE
    fail -> ERROR ("Network initialization error.") --Enter--> SELECT_INTERFACE
IDLE --r--> RECEIVER_WAITING_PING
IDLE --i--> BROWSE_FILES (load_directory)
```

The socket is created at this point, not at start-up. This keeps the program usable
(for example to show the error message) when the user lacks privileges.

### 3.3 Sequence diagram of a standard transfer

The diagram below shows one complete transfer. The NACK loop is drawn after the data loop
for readability, but NACKs are also sent and answered while data is still flowing. If no
fragment is lost, the NACK loop does not run.
Both peers run the same binary; the two lifelines are the sender and the receiver.

```mermaid
sequenceDiagram
    autonumber
    participant U as User (keyboard)
    participant S as Sender engine
    participant W as Wire (Ethernet)
    participant R as Receiver engine
    participant F as File (mmap)

    U->>R: press r (listen on interface)
    Note over R: state = WAITING_PING

    U->>S: select file and press s
    Note over S: state = SENDING_PING
    S->>W: PING (broadcast, total_bytes, mtu, name)
    Note over S: state = WAITING_PONG
    W->>R: PING
    R->>F: open, posix_fallocate, mmap target file
    R->>W: PONG (negotiated_mtu, total_fragments)
    Note over R: state = RECEIVING
    W->>S: PONG (locks target MAC)
    Note over S: state = TRANSFERRING

    loop every tick, batches of up to 256 frames
        S->>S: pread batch into staging_buf
        S->>W: sendmmsg DATA frames (header + payload)
        W->>R: recvmmsg DATA frames
        R->>F: memcpy payload at (seq-1)*payload
        R->>R: set bitmap bit, update highest_seq
    end

    S->>S: all fragments sent, state = WAITING_NACK
    loop every 200 ms while holes exist
        R->>W: NACK (up to 349 missing per frame, 5000 per round)
        W->>S: NACK
        S->>W: DATA retransmissions (budget 1024 per tick)
        W->>R: DATA retransmissions
    end

    R->>W: DONE (all bytes present)
    R->>F: munmap, close
    Note over R: state = DONE
    W->>S: DONE
    Note over S: state = DONE
    U->>S: press Enter (reset)
    U->>R: press Enter (reset)
```

### 3.4 The state machines

The state variable is shared, so a single process is at any moment either a sender
or a receiver (or idle).

```mermaid
stateDiagram-v2
    [*] --> SELECT_INTERFACE
    SELECT_INTERFACE --> IDLE: setup ok
    SELECT_INTERFACE --> ERROR: setup failed

    IDLE --> RECEIVER_WAITING_PING: key r
    IDLE --> BROWSE_FILES: key i
    BROWSE_FILES --> IDLE: ESC or b
    BROWSE_FILES --> SENDER_ARCHIVING: folder chosen
    BROWSE_FILES --> SENDER_SENDING_PING: file chosen

    BROWSE_FILES --> ERROR: cannot open file

    SENDER_ARCHIVING --> SENDER_SENDING_PING: tar ok
    SENDER_ARCHIVING --> ERROR: tar failed
    SENDER_SENDING_PING --> SENDER_WAITING_PONG: PING sent
    SENDER_WAITING_PONG --> SENDER_TRANSFERRING: PONG, data to send
    SENDER_WAITING_PONG --> SENDER_WAITING_NACK: PONG, empty file
    SENDER_WAITING_PONG --> ERROR: 20 PINGs unanswered
    SENDER_WAITING_PONG --> ERROR: invalid MTU
    SENDER_TRANSFERRING --> SENDER_WAITING_NACK: EOF sent
    SENDER_TRANSFERRING --> ERROR: file shrank or read error
    SENDER_TRANSFERRING --> ERROR: 30 s without progress
    SENDER_WAITING_NACK --> DONE: OP_DONE received
    SENDER_WAITING_NACK --> ERROR: 120 retries without answer

    RECEIVER_WAITING_PING --> RECEIVER_RECEIVING: PING accepted
    RECEIVER_WAITING_PING --> DONE: empty file
    RECEIVER_WAITING_PING --> ERROR: invalid MTU, file too large, or setup failed
    RECEIVER_RECEIVING --> DONE: all bytes received, file
    RECEIVER_RECEIVING --> RECEIVER_EXTRACTING: all bytes received, folder
    RECEIVER_RECEIVING --> ERROR: 30 s without data
    RECEIVER_EXTRACTING --> DONE: tar extracted or failed

    DONE --> IDLE: Enter, r or i
    ERROR --> IDLE: Enter, r or i (socket open)
    ERROR --> SELECT_INTERFACE: Enter, r or i (no socket)
```

**Reading the diagram.** Every arrow is caused by either a key press (handled in
`handle_user_input`), a frame arriving (handled inside a tick), or a timer expiring.
Note that `DONE` and `ERROR` are both *terminal for the transfer* but not for the
program: the user returns to `IDLE` with a key (or to `SELECT_INTERFACE` if the network
setup failed).

### 3.5 What happens in one tick of each engine

**Sender data loop (`STATE_SENDER_TRANSFERRING`).**

```text
while sent_this_cycle < 256 and not EOF and not error:
    remaining  = total_fragments - (sequence - 1)
    want       = min(remaining, 256)
    batch_off  = (sequence - 1) * payload
    got        = pread(file, staging_buf, want * payload, batch_off)
    if got short: error, stop
    build n headers (full frames + optional short last frame)
    sent = sendmmsg(socket, tx_msgs, n)
    sequence += sent            # only what the kernel accepted
    if sent > 0: last_control_ms = now
    if sent < n: break          # backpressure, resume next tick
    if the EOF fragment was in this batch: EOF reached
if error: STATE_ERROR
else if EOF: STATE_WAITING_NACK
else if now - last_control_ms >= 30 s: STATE_ERROR      # stalled
else: drain_control(RETX_BUDGET_PER_TICK)
```

With the current constants the loop body runs once per tick. A full batch of 256 frames
reaches the limit, a partial send breaks out, and a shorter batch is always the last one of
the file. A tick therefore never sends more than 256 new frames.

**Receiver data loop (`RECEIVING`).**

```text
budget = 64
while state is WAITING_PING or RECEIVING and budget > 0:
    budget--
    vlen = recvmmsg(socket, rx_msgs, 256, MSG_DONTWAIT)
    if vlen < 0: break          # queue empty
    for each frame in rx_frames[0..vlen-1]:
        classify by state and opcode (see 2.7.7)
then NACK pacing (every 200 ms)
then DONE responder / extraction
```

Using `MSG_DONTWAIT` makes `recvmmsg` return immediately with `-1` (`EAGAIN`) when the
queue is empty, so the loop never blocks the UI.

### 3.6 Termination and cleanup

The program ends in one of two ways:

1. **The user presses `q`.** `handle_user_input` sets `ctx.running = 0`. The `while`
   condition fails at the next check and the cleanup code runs.
2. **A signal arrives** (`Ctrl+C` or `SIGTERM`). `handle_signal` sets
   `g_shutdown_requested`, which the loop condition also tests.

Cleanup order (see 2.8.4):

```text
unlink temporary tar (if any)
restore original MTU (if changed)
munmap receive mapping, close file, close socket, free bitmap
print RT_STATS (if requested)
endwin()                       <- terminal restored last
return 0
```

What cleanup does **not** do: it does not delete a partially received file. See
Section 5.5.

---

## 4. Memory and Resource Management

### 4.1 Memory categories used

The program uses four kinds of memory. Knowing which is which explains why there are
almost no `malloc` calls.

| Kind | Where | Lifetime | Examples |
|---|---|---|---|
| **Static storage (`.bss`)** | Global variables and `static` locals | Whole program, zero-initialised | `ctx` (281,016 B), `staging_buf` (2,291,200 B), `rx_frames` (2,296,832 B) |
| **Stack** | Local variables | One function call | `struct custom_frame tx_frame` (8972 B), `unsigned char buffer[65536]` in `drain_control` |
| **Heap (`malloc` family)** | Dynamic allocation | Until `free` | `bitmap` (`calloc`), `strdup` copies, `scandir` arrays |
| **Kernel memory** | Behind file descriptors | Until `close` | socket buffers, page cache of the mapped file |

**Static total.** Roughly 4.6 MB of static buffers are used by the two engines
(`staging_buf` + `rx_frames` + the descriptor arrays) plus about 281 KB for `ctx`.

**Stack depth.** Several functions declare a 64 KB local buffer (`unsigned char
buffer[65536]`). Because the stack of the main thread is typically 8 MB, this is safe,
but it is worth knowing: `drain_control`, the `WAITING_PONG` branch and the `DONE`
branch each declare one, inside a loop, so the same 64 KB stack slot is reused.

### 4.2 Heap allocations

| Allocation | File and line (approx.) | Size | Freed by |
|---|---|---|---|
| `calloc(total_fragments + 1, 1)` → `ctx->bitmap` | `receiver_engine.c` ~249 | one byte per fragment | `reset_transfer_context` (main.c), receiver error paths (30 s timeout, setup failure), `main()` cleanup |
| `strdup(target_path)` → `path_copy` | `main.c` ~127 | a few hundred bytes | `free(path_copy)` immediately after use |
| `strdup(target_path)` → `p1`, `p2` | `sender_engine.c` ~227–228 | path length | `free(p1); free(p2);` at the end of the archiving branch, including the out-of-memory branch |
| `scandir` array and each `dirent` | `file_browser.c` ~37 | one array per directory | each entry `free`d in the loop; the array freed at the end |
| `getifaddrs` list | `network_core.c` ~22 | one node per address | `freeifaddrs` at the end of `discover_interfaces` |

The `bitmap` is the only long-lived heap object. Its size is `total_fragments + 1`
bytes: for a 1 GiB file with 8950-byte fragments it is about 120 KB.

### 4.3 File descriptors and system resources

| Resource | Opened in | Closed in | Notes |
|---|---|---|---|
| Raw socket `ctx->sock_fd` | `setup_network` (`network_core.c`) | `main()` cleanup, or `setup_fail` on a setup error | After a successful setup it stays open for the whole session. After a failed one `sock_fd` is `-1`. |
| Source file `ctx->file_fd` (sender) | `handle_user_input` (`main.c`) | `reset_transfer_context` | Stays open until the user acknowledges DONE or ERROR. |
| Archive for folders (sender) | `sender_engine_tick` (ARCHIVING) | `reset_transfer_context` (unlink) and `main()` (unlink) | The archive is deleted on reset and on exit. |
| Target file `ctx->file_fd` (receiver) | `receiver_engine_tick` (PING) | After completion, timeout, error paths and cleanup | Closed right after `munmap` on completion. |
| Memory mapping `ctx->file_map` (receiver) | `mmap` in PING handling | `munmap` on completion, timeout, reset and cleanup | Its length must equal `total_bytes`. |
| `tar` child process | `fork()` in `execute_tar_safe` | `waitpid` in the parent | Blocks the loop while `tar` runs; this is intentional (simple and short for typical folders). |
| Terminal (ncurses) | `initscr` in `init_tui` | `endwin` in `cleanup_tui` | Must be restored even on error. |

### 4.4 Ownership map: who allocates and who releases

```mermaid
flowchart LR
    subgraph ALLOC["Allocation points"]
        A1["receiver PING:<br/>calloc bitmap"]
        A2["receiver PING:<br/>open + posix_fallocate + mmap"]
        A3["setup_network:<br/>socket()"]
        A4["sender ARCHIVING:<br/>fork + tar, open archive"]
        A5["browser Enter:<br/>open source file"]
    end
    subgraph FREE["Release points"]
        F1["reset_transfer_context"]
        F2["receiver completion:<br/>munmap + close"]
        F3["receiver 30 s timeout"]
        F4["main cleanup"]
        F5["setup_fail"]
    end
    A1 --> F1
    A1 --> F3
    A1 --> F4
    A2 --> F2
    A2 --> F3
    A2 --> F1
    A2 --> F4
    A3 --> F4
    A3 --> F5
    A4 --> F1
    A4 --> F4
    A5 --> F1
```

**The invariant that prevents leaks.** Before entering the receiver `WAITING_PING`
path that allocates `bitmap`, the previous transfer must have been reset, which frees
any previous bitmap. This is guaranteed by the UI: the only way back to
`WAITING_PING` from `DONE` or `ERROR` is through `reset_transfer_context`.

### 4.5 Memory mapping in detail

The receiver does not call `write()` for each fragment. Instead it maps the target
file into the address space:

```c
ctx->file_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
posix_fallocate(ctx->file_fd, 0, total_bytes); // final size, disk blocks reserved
ctx->file_map = mmap(NULL, total_bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED, ctx->file_fd, 0);
```

* `posix_fallocate` gives the file its final size **and reserves the disk blocks**. With
  `ftruncate` the file would be sparse, and on a full disk the first write into an
  unallocated page would raise `SIGBUS` and kill the process. Here the lack of space is
  reported up front, as a return value (an error number, not `-1`), and handled like any
  other setup failure. The call runs inside the receive path, before the PONG is sent
  (see Section 5.6, item 2).
* `mmap` returns a pointer `file_map` such that `file_map[k]` is byte `k` of the file.
  Writing through the pointer modifies the page cache; the kernel writes the dirty pages
  to disk later. Neither `munmap` nor `close` forces this, and the program never calls
  `msync` or `fsync`: `OP_DONE` means "complete in memory", not "safely on disk".
* `MAP_SHARED` makes the changes visible to the file, as opposed to `MAP_PRIVATE`
  (copy-on-write).

**This is not zero-copy.** The comments in `receiver_engine.c` say "zero-syscall": the
*receive path* avoids a `write()` system call per fragment. The data is
still copied twice on the way in: once by `recvmmsg` from the kernel socket buffer into
`rx_frames[i]`, and once by `memcpy` from `rx_frames[i].payload` into `file_map`. On the
send side the payload is copied from the file into `staging_buf` by `pread` and then
gathered into the kernel's socket buffer by `sendmmsg`. True zero-copy would require
`PACKET_MMAP`/`PACKET_TX_RING` rings and a different architecture; the project does not
use them.

### 4.6 Leak-prevention practices visible in the code

* **Every `strdup` has a matching `free`,** including the failure branch (`free(p1);
  free(p2);` runs when either copy failed, because `free(NULL)` is a no-op).
* **`scandir` entries are freed even when the list is truncated** (`file_browser.c`
  lines 62–63), not only in the normal path.
* **The bitmap pointer is set to `NULL` after `free`** (`ctx->bitmap = NULL`), so a
  second free or a later check `if (ctx->bitmap != NULL)` is harmless.
* **`munmap` is guarded by `file_map != NULL && file_map != MAP_FAILED`** in every place
  where it is called.
* **`file_fd` is set to `-1` after `close`,** and every close is guarded by `>= 0`.

### 4.7 Known gaps in resource handling

* After a successful receive, the `bitmap` remains allocated until the user presses
  Enter. Its size is small (one byte per fragment), so this is harmless in practice, but
  it is not freed at the moment the transfer completes.

---

## 5. Error Handling and Edge Cases

### 5.1 Error conventions

The code uses five different conventions. Reading a function's return value requires
knowing which one it follows.

| Convention | Example | Meaning |
|---|---|---|
| **0 = success, negative = error code** | `setup_network` returns `0`, `-1`…`-4` | The caller can tell apart failure causes. Only `0` is success. |
| **-1 with `errno`** | `socket`, `open`, `mmap`, `recvfrom`, `recvmmsg` | The system call failed; `errno` (from `<errno.h>`) says why. The project rarely reads `errno`; it mostly treats any `< 0` as "no data" or "failed". |
| **0 or an error number** | `posix_fallocate` | Success is `0`; a failure returns the error code directly and does not use `-1`. |
| **Boolean flag** | `drain_control` returns `1` when `OP_DONE` was read | A yes/no result for the caller. |
| **Application state** | `ctx->state = STATE_ERROR` + `ctx->status_msg` | The primary error channel toward the user. Errors do not terminate the program. |

The `status_msg` buffer is the human-visible error channel. Each error branch writes a
sentence there with `snprintf`, which is bounded by the buffer size. The UI displays it
on the next redraw.

### 5.2 Error propagation strategy

The project follows the principle **"fail the transfer, not the program"**:

1. A low-level failure (for example `open` returns `-1`) is detected locally.
2. The code releases what it allocated for that transfer (see Section 4).
3. The state moves to `STATE_ERROR` with an explanatory message.
4. The main loop keeps running; the user sees the message and presses Enter to return
   to `IDLE`, or to interface selection if there is no usable socket.

The only fatal path is an explicit quit (`q`) or a signal. `main` always reaches the
cleanup code, so resources are released even after an error.

### 5.3 Checked system calls (summary)

| System call | Checked? | What happens on failure |
|---|---|---|
| `socket` | Yes | `setup_network` returns `-1` → `STATE_ERROR`. |
| `ioctl(SIOCGIFINDEX / SIOCGIFHWADDR)` | Yes | Returns `-2` / `-3` → `STATE_ERROR`. |
| `ioctl(SIOCGIFMTU / SIOCSIFMTU)` | Partly | Failure to raise MTU silently keeps the original MTU (intended fallback). |
| `bind` | Yes | Returns `-4` → `STATE_ERROR`. |
| `setsockopt` (PACKET_*, SO_*BUF) | No (except fallback chain) | Failure is silently ignored; the actual buffer size is checked with `getsockopt` and a warning is shown. |
| `getifaddrs` | Yes | If it fails, the interface list stays empty. |
| `open` (target file) | Yes | `STATE_ERROR` with a message. |
| `posix_fallocate`, `mmap` | Yes | Cleans up everything allocated for the transfer and sets `STATE_ERROR`. |
| `calloc` (bitmap) | Yes | Same cleanup path as above. |
| `open` (source file) | Yes | `STATE_ERROR` ("Cannot open"). |
| `lseek` | No | Size could be wrong if it fails. It is rarely a problem on regular files. |
| `pread` | Yes | `<= 0` or short read → `STATE_ERROR` ("file became unreadable"). |
| `sendmmsg` | Partly | `< 0` is treated as `0` frames sent; the next tick retries from the same sequence, and 30 s without progress ends in `STATE_ERROR`. Partial sends are handled by `sent < n`. The retransmission path ignores the result. |
| `sendto` (control frames) | No | Lost control frames are recovered by timeouts and retries (PING every 500 ms, DONE_REQ every second). |
| `recvfrom`, `recvmmsg` | Yes | `< 0` means "no data right now" (`MSG_DONTWAIT`), not an error. |
| `fork`, `execvp`, `waitpid` | Yes | `fork` failure → `-1`; `execvp` failure → child exits 127; the caller reports "failed to create tar archive". |
| `mkdir` (extraction) | No | If the folder already exists, the archive is extracted into it (contents are merged). On any other failure `tar` also fails and the error message is shown. |
| `unlink` | No | Cleanup is best-effort; a file that cannot be removed remains on disk. |
| `usleep` | No | It cannot fail in practice. |

### 5.4 Robustness against hostile or buggy peers

The fields that drive memory and file offsets are validated:

| Wire field | Check | Location |
|---|---|---|
| Frame length | `frame_len < MIN_FRAME_LEN` → skip | `receiver_engine.c` ~161 |
| EtherType | Must equal `0x88B5`, else skip | both engines |
| `sender_mtu` | `neg_payload_size < 64` → `STATE_ERROR` | `receiver_engine.c` ~190 |
| `total_bytes` (file size) | Fragment count must be `< UINT32_MAX`, else `STATE_ERROR`; a failing `posix_fallocate` or `mmap` is handled | `receiver_engine.c` ~199–257 |
| File name | `sanitize_filename` replaces `/`, `\`, control characters; `.` and `..` → `unnamed` | `receiver_engine.c` ~83 |
| `seq_num` (DATA) | Must be in `[1, total_fragments]` | `receiver_engine.c` ~305 |
| `data_size` (DATA) | Must equal the size implied by the sequence number | `receiver_engine.c` ~315 |
| Duplicate DATA | Skipped via the bitmap, counted in `dbg_dup_frames` | `receiver_engine.c` ~306 |
| `negotiated_mtu` in PONG | `neg_payload_size < 64` → `STATE_ERROR`. `total_fragments` is not checked directly; a count that is too high ends in a short `pread` and `STATE_ERROR`. | `sender_engine.c` ~300 |
| NACK `count` | Clamped to 349 and validated against frame length | `sender_engine.c` ~183–187 |
| NACK sequence numbers | Must be in `[1, total_fragments]`, and `< sequence` | `sender_engine.c` ~112–115 |

**What this protects.** Malformed DATA frames cannot write outside the file mapping, and a
file name cannot contain a path that leaves the working directory.

**What it does not protect.** The protocol has no authentication or encryption, so it is
only suitable for trusted networks:

* Source MAC addresses are not checked on DATA, NACK or DONE frames. Any host on the segment
  can inject file content or make the sender believe that the transfer is complete.
* A peer can make the receiver reserve a large file, limited by the free disk space and by
  the fragment limit, or overwrite an existing `recv_<name>`.
* Folder archives are handed to `tar` as they are. When the receiver runs as root, `tar`
  restores the owners and permissions stored in the archive, including setuid bits.

### 5.5 Timeouts and liveness

Each timeout is a deliberate guard against a deadlock. The table lists all of them.

| Where | Trigger | Action |
|---|---|---|
| Sender, `WAITING_PONG` | 500 ms without PONG | Resend PING. |
| Sender, `WAITING_PONG` | 20 PINGs without PONG (~10 s) | `STATE_ERROR`: "No receiver found". |
| Sender, `TRANSFERRING` | 30 s without a frame accepted by `sendmmsg` (and without NACKs) | `STATE_ERROR`: "cannot send on …". |
| Sender, `WAITING_NACK` | 1 s without control frame | Send `OP_DONE_REQ`. |
| Sender, `WAITING_NACK` | 120 `OP_DONE_REQ` without answer (~2 min) | `STATE_ERROR`: "Receiver stopped responding". |
| Receiver, `RECEIVING` | 1 s without DATA | Scan an extra `NACK_TAIL_PROBE` fragments. |
| Receiver, `RECEIVING` | 30 s without DATA | Discard partial file, `STATE_ERROR`. |
| Receiver, `DONE` | Any `OP_DONE_REQ` | Re-send `OP_DONE`. |
| Receiver, `DONE` | Matching PING after an empty file | Re-send PONG and `OP_DONE`. |
| Both | Clock jumps | Not handled: `gettimeofday` is the wall clock (see note below). |

**Note on the clock.** `current_time_ms()` uses `gettimeofday`, which follows the
system's wall clock. If NTP steps the clock backwards during a transfer, a timeout
could expire too early or too late. `clock_gettime(CLOCK_MONOTONIC, ...)` is immune to
this and is the recommended replacement.

**Note on the receiver's `DONE` loop.** It reads every pending frame in a `while (1)`
loop until `recvfrom` fails. Under a very busy interface this loop is unbounded within
one tick (it is not capped like the data loop). This is harmless in the usual case
because the interface is quiet after completion, but it is the only unbounded loop in
the receive path.

### 5.6 Known edge cases and limitations

The following points were verified by reading the code. They describe current
behaviour; none of them corrupts a completed transfer.

1. **Quitting during a receive leaves a partial file.** `main()` cleanup unmaps and
   closes the target file but does not `unlink` it (only the 30-second timeout does).
   The user finds a `recv_<name>` file with holes.
2. **Disk reservation delays the PONG.** `posix_fallocate` runs before the PONG, inside
   the receive tick. On filesystems with native support it is normally quick. Where the
   filesystem lacks it, the C library emulates it by writing to every block, and for a
   very large file this could outlast the sender's PING retries (about 10 s).
3. **Folder archive is created in the current working directory,** not next to the
   source folder: `temp_tar_path` is a relative path (`./<name>_transfer.tar`), and `tar` writes
   it relative to the process's working directory. The `-C` option is used only to read
   the source.
4. **`retransmit_fragments` returns the number of frames built, not sent.** The value is
   used to decide whether the budget is exhausted, so a kernel refusal of frames is not
   counted. It has no effect on correctness, because the receiver asks again.
5. **Fragments are validated only by size and sequence.** There is no checksum of the
   payload and no whole-file hash. The Ethernet frame check sequence (CRC) protects each
   frame in the NIC, and an unnoticed corruption that passes the CRC is extremely
   unlikely, but the program does not verify the final file's integrity.
6. **All traffic on the interface is delivered to the program.** Both sockets use
   `ETH_P_ALL`, so every frame on the link is copied to user space and then discarded if
   its EtherType is not `0x88B5`. On a busy network this costs CPU. Binding to the
   EtherType (`htons(CUSTOM_ETHERTYPE)` in both `socket()` and `sll_protocol`) would
   filter in the kernel and is compatible with binding to one interface.
7. **`total_fragments` is a `uint32_t`.** A PING that needs `UINT32_MAX` fragments or
   more is refused by the receiver (about 38 TB with 8950-byte fragments, about 6 TB with
   a 1500-byte MTU). The sender does not check this itself: it takes the count from the
   PONG.
8. **The receiver's NACK limit.** At most 5000 fragments are requested per round. For a
   file with more holes, several rounds are needed. This is intentional (it bounds the
   size of the sender's work per round) but it is the reason the screen can show the same
   number for a while.
9. **`int main()` uses the old-style declaration.** `int main(void)` is the strict form;
   the difference is cosmetic.
10. **One NACK frame can be lost at the budget boundary.** In `drain_control`, the
    budget is checked after `recvfrom` has already removed the frame from the kernel
    queue. The NACK that exhausts the budget is therefore discarded, and the receiver
    re-requests its holes 200 ms later. The loss is small (one frame per tick, plus the
    unserved tail of the previous one), but a check of `used >= budget` placed *before* `recvfrom` would save the whole frame. This
    point is documented here and not changed in the code.
11. **Only `SIGINT` and `SIGTERM` are handled.** Closing the terminal (`SIGHUP`) or
    `SIGKILL` skips the cleanup: the MTU can stay at 9000 and a temporary archive can be
    left on disk.
12. **The path MTU is not probed.** Peers agree on the lower of their own MTUs. If a switch
    between them drops jumbo frames, the handshake works but no full DATA frame arrives,
    and the receiver times out after 30 s.

### 5.7 Behaviour under failure, summarised

| Failure | Detected by | User sees | Resources released |
|---|---|---|---|
| No raw-socket permission | `setup_network` returns `-1` | "Network initialization error.", then interface selection | None (socket never opened) |
| Other network setup error | `setup_network` returns `-2` … `-4` | Same as above | Socket closed (MTU restored after a `bind` failure) |
| Sender's link goes down mid-transfer | 30 s without progress | "cannot send on … Transfer aborted." | Source file stays open until Enter |
| Announced file too large | fragment count `>= UINT32_MAX` | "announced file is too large." | Nothing allocated |
| No receiver on the segment | 20 PINGs unanswered | "No receiver found on …" | Sender file stays open until Enter |
| Sender disappears mid-transfer | 30 s without DATA | "Sender stopped responding. Incomplete file discarded." | File deleted, bitmap and mapping freed |
| Disk full while creating the file | `posix_fallocate` or `mmap` fails | "cannot create … (disk full or permission denied)" | File deleted, bitmap freed |
| Source file shrinks during send | short `pread` | "file became unreadable during transfer." | File stays open until Enter |
| `tar` missing or failing | `execute_tar_safe` returns non-zero | "failed to create tar archive" / "Error extracting archive" | Sender: archive unlinked on reset. Receiver: `recv_<name>.tar` is kept |
| Ctrl+C during a transfer | `g_shutdown_requested` | (program exits) | Socket, mapping, MTU restored; partial file kept (see 5.6, item 1) |

---

## 6. Glossary of C Concepts Used

This section explains, in plain language, the low-level C constructs that appear in
the project. Each entry includes a link to where it is used.

### 6.1 Memory and pointers

**Pointer.** A variable that stores the address of another variable. `AppContext *ctx`
means "`ctx` is the address of an `AppContext`". The `->` operator reads a field through
a pointer: `ctx->state` is `(*ctx).state`. Every module receives the global state this
way (Section 2.1.6).

**Buffer.** A contiguous block of memory used to hold data. In this project the buffers
are arrays of bytes: `staging_buf` holds one batch of file data; `buffer[65536]` holds
one received frame.

**Pointer arithmetic.** Adding an integer to a pointer moves it by that many *elements*
(not bytes). `dir_entries + k` moves by `k * sizeof(FileEntry)`. The project often uses
`unsigned char *` (a byte pointer) to move by bytes: `file_map + offset` and
`staging_buf + i * neg_payload_size` (Sections 2.6.2, 2.7.7).

**Array decay.** An array name used as a value turns into a pointer to its first
element. `rx_frames` in `receiver_engine_init` becomes `&rx_frames[0]` in
`rx_iov[i].iov_base = &rx_frames[i]`.

**`void *`.** A pointer to "untyped" memory. `qsort` and `memcpy` take and return
`void *`. The caller is responsible for the correct type (Section 2.4.1).

**`const` pointer.** `const char *in` promises the function will not write through
`in` (Section 2.7.5). `char *const args[]` means the array of pointers is const in the
sense of "cannot be re-pointed" (Section 2.2.5).

**`NULL`.** The null pointer, meaning "no object here". Tested with `== NULL` or
`!= NULL`. In this project it marks unallocated resources such as `file_map` and
`bitmap`.

**`MAP_FAILED`.** A special value, `(void *)-1`, returned by `mmap` on error. It is not
`NULL`, so both must be tested (Section 2.8.2).

### 6.2 Dynamic and static allocation

**`malloc` / `calloc` / `free`.** `malloc(n)` reserves `n` bytes on the heap and returns
a pointer (or `NULL`). `calloc(count, size)` does the same and zeroes the memory. `free`
returns it. In the project `calloc` is used for the bitmap, which must start with all
zeros (no fragment received) (Section 4.2).

**`strdup`.** Allocates a copy of a string (`malloc` plus `memcpy`, including the NUL).
The caller must `free` it.

**Static storage.** Variables declared outside functions, or with `static` inside them,
live for the whole program. Their memory is reserved when the program loads and is
zeroed. This is why the big staging and reception buffers cost nothing at run time to
allocate (Section 4.1).

**Stack.** Local variables live on the stack and vanish when the function returns.
Large local arrays (64 KB) are possible but consume stack space.

### 6.3 Structs, unions and layout

**`struct`.** A group of named fields laid out in memory one after another.
`struct file_meta` has four fields and occupies 8 bytes (Section 2.1.3).

**Padding and `__attribute__((packed))`.** The compiler normally inserts unused bytes
between fields so that each field starts at an address that suits the CPU. The `packed`
attribute removes them, so the struct's bytes match the wire format exactly. The cost
is that accesses to misaligned fields can be slower on some CPUs, and taking the address
of a packed field is dangerous (Section 2.6.8 for the aligned copy of NACK sequences).

**`sizeof`.** A compile-time operator giving the size of a type or variable in bytes. It
is used everywhere to size `memset`, `memcpy`, `snprintf`, and `recvfrom` calls. Using
`sizeof` rather than a literal number keeps the code correct when a struct changes.

**`typedef`.** Gives a new name to a type: `typedef struct {...} FileEntry;` lets the
code write `FileEntry` instead of `struct {...}`. `typedef enum {...} AppState;` does
the same for an enumeration (Section 2.1.4).

**`enum`.** A list of named integer constants. `STATE_IDLE` is simply a number, but the
name documents its meaning and the compiler can warn if a `switch` is incomplete.

**Choosing integer sizes.** Fields are sized by the range they must hold: `total_bytes`
is 64-bit so that any file size fits, while `total_fragments` is 32-bit because the
number of fragments is much smaller (Section 5.6, item 7).

### 6.4 Fixed-width integers and byte order

**`<stdint.h>` types.** `uint8_t` is exactly 8 bits, `uint16_t` 16 bits, `uint32_t` 32
bits, `uint64_t` 64 bits, unsigned. Using them makes the wire format independent of the
platform (`int` may be 16, 32 or 64 bits in theory).

**`sig_atomic_t`.** An integer type that can be read or written in one indivisible
operation even if a signal interrupts it (Section 2.2.2).

**Network byte order.** Big-endian. Multi-byte fields on the wire use it:
`htons`/`ntohs` for 16 bits, `htonl`/`ntohl` for 32 bits, `raw_hton64` /
`raw_ntoh64` for 64 bits (Section 2.1.2). The `h` means "host", the `n` means
"network".

**Endianness.** The order in which a CPU stores the bytes of a multi-byte number. x86 is
little-endian (the least significant byte first). The conversion functions hide this.

### 6.5 Bitwise and flag operations

**Bitwise operators.** `&` (AND), `|` (OR), `^` (XOR), `<<` and `>>` (shifts), `~`
(NOT). They work on individual bits. Used in `raw_bswap64`:
`(v >> (i * 8)) & 0xFF` extracts byte `i`, and `(r << 8) | byte` appends it.

**Mask.** A constant such as `0xFF` (binary `11111111`) used with `&` to keep only the
lowest eight bits.

**Flags.** A set of independent options combined with `|`. The socket options
`MSG_DONTWAIT`, `SOCK_RAW`, `MAP_SHARED` and `PROT_READ | PROT_WRITE` are flags. Each
has its own bit so they can be combined.

**Bitmap (the protocol meaning).** A `uint8_t` array where `bitmap[k] == 1` means
"fragment `k` received". One byte per fragment is simpler than packing eight fragments
per byte, at the cost of eight times the memory (Section 4.2).

### 6.6 Function pointers and callbacks

**Function pointer.** A variable that holds the address of a function. The signal
handler is passed this way: `signal(SIGINT, handle_signal)` gives the kernel the address
of `handle_signal`, which it calls later when the signal arrives (Section 2.2.3).

**Comparator callback.** `qsort` takes a pointer to a comparison function and calls it
for pairs of elements. This is the "inversion of control" pattern: the library decides
when to call the user's function (Section 2.4.1).

**Why the comparator takes `const void *`.** `qsort` works with any element type, so
its callback must use the most generic pointer type.

### 6.7 Strings and text

**String.** An array of `char` terminated by a zero byte (`'\0'`). Functions such as
`strlen`, `strcmp`, `strncmp` and `strcasecmp` rely on that terminator.

**`snprintf`.** Formats text into a buffer with a size limit, so it never overflows. It
is preferred over `sprintf` throughout the project (Section 5.1).

**`strncpy` and `snprintf` caveats.** `strncpy` does not always add the terminator, so
the code writes `buf[size-1] = '\0'` explicitly after using it (see `main.c` ~133).

**`dirname` and `basename`.** Split a path into its directory and file name. They may
modify their argument, which is why the project passes copies (Sections 2.6.9, 2.8.3).

### 6.8 System programming constructs

**File descriptor.** A small integer returned by `open`, `socket`, etc., that refers to a
kernel object. `-1` means "none". Each must be closed (Section 4.3).

**System call.** A request from the program to the kernel, such as `read`, `mmap`,
`sendmmsg`. The C library provides wrappers with the same names.

**`errno`.** A global variable set by a failed system call to a code such as `EAGAIN`.
The project tests return values and rarely reads `errno` (Section 5.1).

**Raw socket (`AF_PACKET`).** A socket that sends and receives complete link-layer
frames, bypassing the IP stack. It needs elevated privileges (Section 1.1).

**`ioctl`.** A general-purpose system call for device-level operations, here reading and
writing interface properties (index, MAC, MTU). Its argument is a `struct ifreq`
(Section 2.3.2).

**`mmap` and `munmap`.** `mmap` makes a region of a file appear as memory; `munmap`
removes it. Writes to the memory are written to the file by the kernel (Section 4.5).

**`fork` and `execvp`.** `fork` creates a copy of the running process. In the child,
`execvp` replaces the copy with a new program (here `tar`). `waitpid` in the parent
waits for the child to finish (Section 2.2.5).

**`sendmmsg` / `recvmmsg`.** Send or receive several messages in one system call. They
reduce the cost of crossing from user space into the kernel, which is the main reason
the program is fast (Sections 2.6.2, 2.7.1).

**Scatter-gather (`struct iovec`).** A list of memory regions that the kernel treats as
one message. The header and payload of a frame live in different buffers, and the
kernel assembles them without the program having to copy them together (Section 2.6.1).

**Non-blocking I/O (`MSG_DONTWAIT`, `O_NONBLOCK`-like behaviour).** The call returns at
once with `-1` when no data is ready, instead of waiting. This lets one thread service
the keyboard, the screen and the network in turn.

**Signal.** An asynchronous notification from the kernel (for example Ctrl+C sends
`SIGINT`). A handler function runs at an arbitrary point, so it must be very simple
(Section 2.2.3).

### 6.9 Preprocessor and build

**`#include`.** Copies the text of another file into the current one before compilation.
Quotes (`"..."`) search the project directory first; angle brackets (`<...>`) search the
system directories (Section 1.4).

**Include guard.** `#ifndef NAME / #define NAME / #endif` makes a header safe to include
more than once (Section 2.1).

**`#define`.** Defines a textual macro. Constants such as `BATCH_SIZE` are replaced by
their value before compilation. A macro with parentheses such as
`MIN_FRAME_LEN (14 + sizeof(...))` is evaluated as an expression.

**`static` on functions and variables at file scope.** The name is private to the
`.c` file (internal linkage). This is the project's main tool for encapsulation: each
module exposes only the functions listed in its `.h` (Section 1.4).

**`extern`.** Declares a variable defined elsewhere. Used for `g_shutdown_requested` in
`system_utils.h`.

**`inline`.** A hint that the function body may be inserted at each call site.
`static inline` in `protocol.h` gives each `.c` file its own inlinable copy.

**Dependency files (`-MMD -MP`).** The Makefile asks the compiler to write a `.d` file
that lists every header each object depends on. Make then rebuilds the objects when a
header changes. This is essential here because `AppContext` is used by everything: a
stale object with an old layout would corrupt memory.

**Compiler warnings used.** `-Wall -Wextra` enable the common checks; `-O2` enables the
optimiser; `-D_GNU_SOURCE` enables Linux/GNU extensions such as `sendmmsg` and
`recvmmsg`. The link step adds `-lncurses`.

### 6.10 Control flow idioms

**`while` with a state condition.** `while ((state == A || state == B) && budget-- > 0)`
combines the FSM state and a budget counter, so one loop stops either when the state
changes or when the budget is spent.

**`break` versus `continue`.** `continue` skips the rest of the current loop iteration;
`break` leaves the loop. The NACK fix in `drain_control` depends on the difference
(Section 2.6.8).

**Early `return` as a guard.** Several functions return immediately on a precondition
failure (for example `if (n < 0) return;` after `scandir` in `load_directory`).

**Ternary operator `?:`.** `cond ? a : b` picks one of two values. Used for example in
`ctx->is_dir_transfer ? "folder" : "file"`.

**Comma-free `for` with compound conditions.** Loops such as
`for (int i = 0; i < 10 && (scroll_offset + i) < entry_count; i++)` combine two exit
conditions in one place.

---

## Appendix A — Wire format reference

```text
Offset  Size  Field                Byte order   Notes
------  ----  -------------------  ----------   --------------------------------
 0       6    dest_mac             -            FF:FF:FF:FF:FF:FF for PING
 6       6    src_mac              -
12       2    ether_type           big-endian   0x88B5
14       1    meta.opcode          -            OP_PING .. OP_DONE_REQ
15       4    meta.seq_num         big-endian   1-based fragment number
19       2    meta.data_size       big-endian   payload bytes in this frame
21       1    meta.is_eof          -            1 on the last fragment
22     N     payload              -            0 .. 8950 bytes
```

Payload contents by opcode:

| Opcode | Payload | Size |
|---|---|---|
| `OP_PING` | `handshake_info` (total_bytes BE64, sender_mtu BE16, is_dir, filename[256]) | 267 |
| `OP_PONG` | `handshake_response` (negotiated_mtu BE16, total_fragments BE32) | 6 |
| `OP_DATA` | file bytes | `data_size` |
| `OP_NACK` | `nack_payload` (count BE16, sequences[349] BE32) | up to 1398 |
| `OP_DONE` | none | 0 |
| `OP_DONE_REQ` | none | 0 |

Frame sizes on the wire (Ethernet header included): PING 289 bytes, PONG 28 bytes,
DATA up to 8972 bytes (for MTU 9000), NACK up to 1420 bytes, DONE and DONE_REQ 22 bytes.
(Minimum Ethernet frame sizes are padded by the NIC; this is not visible to the program.)

## Appendix B — Environment variables and diagnostics

| Variable | Read in | Effect |
|---|---|---|
| `RT_DEBUG_STATS` | `main.c` (exit) | If set, prints one `RT_STATS` line to stderr with duplicate frames, NACK counts, maximum tick gap, drain and NACK timings, and UI render statistics. |

The line is printed while ncurses is still active, so redirect it to a file:
`RT_DEBUG_STATS=1 ./bin/raw-transfer 2> stats.log`.

The `dbg_*` fields in `AppContext` are updated unconditionally, but their cost is
negligible; only the printing is conditional.

## Appendix C — Build and test artefacts

| File | Purpose |
|---|---|
| `code/Makefile` | Builds `bin/raw-transfer` out of tree; `-MMD -MP` dependency files; `make clean` removes `bin/`. Run `clean` and the build as separate commands: `make clean all` can fail when a source changed since the last build, because `bin/` is removed and not recreated. |
| `scripts/veth-test.sh` | Creates or removes the `veth0`/`veth1` pair used for local testing (`up`, `down`, `status`). |
| `test-files/` | Local sample payloads (`test1.dat`, `test2.dat`). Ignored by git, so not present in a fresh clone. |
