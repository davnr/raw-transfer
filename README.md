<div align="center">

# raw-transfer

**Send files and folders between two Linux machines over bare Ethernet frames.**<br>
No IP addresses, no TCP, no server to configure. Just a cable and a terminal.

![Platform: Linux](https://img.shields.io/badge/platform-Linux-FCC624?logo=linux&logoColor=black)
![Language: C](https://img.shields.io/badge/language-C-00599C)
![UI: ncurses](https://img.shields.io/badge/UI-ncurses-4EAA25)
[![License: GPL v3](https://img.shields.io/badge/license-GPLv3-blue)](LICENSE)

[Quick start](#quick-start) ·
[Usage](#usage) ·
[How it works](#how-it-works) ·
[Security](#security) ·
[Troubleshooting](#troubleshooting) ·
[Architecture](ARCHITECTURE.md)

</div>

```text
┌───────────────────────────────────────────────────────────────────────────────────────┐
│  RAW L2 TRANSFER                                                                      │
│ ---------------------------------------------                                         │
│                                                                                       │
│   Interface: enp3s0 | Network MTU: 9000                                               │
│   Status: Receiving data...                                                           │
│                                                                                       │
│   My MAC: 02:00:00:00:00:01                                                           │
│   Target MAC: 02:00:00:00:00:02                                                       │
│                                                                                       │
│   [##########################--------------] 65% (697932185/1073741824 bytes) [FILE]  │
└───────────────────────────────────────────────────────────────────────────────────────┘
```

## Why raw-transfer

Connecting two machines with a cable should be enough to copy a file. Usually you still
need addresses, a service on one side and credentials on the other. `raw-transfer` skips
all of that: the sender broadcasts an announcement, the receiver answers, and the data
flows in Ethernet frames that the program builds itself.

- **Zero network configuration.** Peers find each other by broadcast; interfaces only need to be up.
- **Files and whole folders.** Folders are packed with `tar` and unpacked on arrival.
- **Loss recovery.** The receiver tracks every fragment and requests only the missing ones.
- **Batched I/O.** Up to 256 frames per system call, written through a memory-mapped file.
- **Automatic jumbo frames.** Tries MTU 9000, agrees on the lower value of the two peers, restores the original on exit.
- **One small binary.** The same program sends and receives. It needs only ncurses and `tar`.

It is a good fit for a direct cable or a trusted LAN. It is **not** a replacement for `scp`
or `rsync` on networks you do not control: see [Security](#security).

## Quick start

**1. Install the dependencies** on both machines (Linux 4.20 or later recommended):

| Distribution | Command |
|---|---|
| Debian / Ubuntu | `sudo apt install build-essential libncurses-dev tar` |
| Fedora / RHEL | `sudo dnf install gcc make ncurses-devel tar` |
| Arch | `sudo pacman -S --needed base-devel ncurses tar` |

**2. Build:**

```bash
git clone https://github.com/davnr/raw-transfer.git
cd raw-transfer
make -C code          # creates bin/raw-transfer
```

**3. Grant the network privileges** (repeat after every build):

```bash
sudo setcap cap_net_raw,cap_net_admin+ep bin/raw-transfer
```

| Capability | Needed for |
|---|---|
| `cap_net_raw` | Opening the raw socket. Required. |
| `cap_net_admin` | Jumbo frames and the 32 MB socket buffers. Optional, but transfers are slower without it. |

Any local user who can execute the binary gets these privileges through it. You can use
`sudo ./bin/raw-transfer` instead, but received files will then belong to root.

## Usage

Start the program from the folder you want to work in: **received files are saved in the
current directory**, and the file browser opens there.

| Step | Receiver | Sender |
|:---:|---|---|
| 1 | Choose the interface, press <kbd>Enter</kbd> | Choose the interface, press <kbd>Enter</kbd> |
| 2 | Press <kbd>R</kbd> to listen | Press <kbd>I</kbd> to open the file browser |
| 3 | | Highlight a file or folder, press <kbd>S</kbd> |
| 4 | Find the result in `recv_<name>` | Wait for "Transfer complete!" |

Start the receiver first: the sender gives up after about 10 seconds without an answer.

> [!WARNING]
> An existing file called `recv_<name>` is overwritten without asking. A received folder is
> merged into an existing `recv_<name>/`.

<details>
<summary><b>All keys</b></summary>

| Screen | Key | Action |
|---|---|---|
| Lists | <kbd>↑</kbd> <kbd>↓</kbd> or <kbd>K</kbd> <kbd>J</kbd> | Move the selection |
| Interface list | <kbd>Enter</kbd> | Use the selected interface |
| Ready | <kbd>R</kbd> / <kbd>I</kbd> | Receive / choose what to send |
| File browser | <kbd>Enter</kbd> | Open a folder, or send a file |
| File browser | <kbd>S</kbd> | Send the selected file or folder |
| File browser | <kbd>Esc</kbd> or <kbd>B</kbd> | Go back |
| Finished or error | <kbd>Enter</kbd> | Continue |
| Anywhere | <kbd>Q</kbd> | Quit |

</details>

### Try it on one machine

No second computer? Use a pair of virtual interfaces. Create them **before** starting the
program, because interfaces are listed only at startup.

```bash
sudo ./scripts/veth-test.sh up      # creates veth0 <-> veth1
# terminal 1: run raw-transfer, choose veth0, press R
# terminal 2: run raw-transfer, choose veth1, press I
sudo ./scripts/veth-test.sh down    # removes them
```

The script's messages are in Italian.

## How it works

```mermaid
sequenceDiagram
    participant S as Sender
    participant R as Receiver
    S->>R: PING (broadcast): name, size, MTU
    R->>S: PONG: agreed MTU, fragment count
    loop Until every fragment has arrived
        S->>R: DATA: numbered fragments, in batches
        R-->>S: NACK: list of missing fragments (at most every 200 ms)
        S-->>R: DATA: only the missing ones
    end
    R->>S: DONE
```

- **Frames** use EtherType `0x88B5`, reserved by IEEE for local experiments.
- **Sending** reads one batch with `pread` and submits it with `sendmmsg`. Headers and payloads stay in separate buffers.
- **Receiving** reads batches with `recvmmsg` and copies each fragment to its final position in the file through `mmap`, so order does not matter.
- **Lost control frames** are covered by retries. If the sender disappears, the receiver gives up after 30 seconds and deletes the incomplete file.

### Performance

A 1 GiB file took about **1.7 s (roughly 630 MB/s)** between two processes on one laptop
(Ryzen 5 PRO 4650U, `veth` pair, both ends in RAM), handshake included, and the copy was
byte-identical. This measures the software, not a network: on real hardware the slowest of
link, disk and CPU sets the limit.

### Project layout

| Path | Contents |
|---|---|
| `code/main.c` | Event loop, keyboard input, cleanup |
| `code/protocol.h` | Wire format, constants, shared state |
| `code/sender_engine.c` | Sender state machine and retransmission |
| `code/receiver_engine.c` | Receiver state machine, reassembly, NACKs |
| `code/network_core.c` | Interface discovery, raw socket, MTU |
| `code/file_browser.c`, `code/ui_render.c` | File browser and terminal interface |
| `code/system_utils.c` | Clock, signals, running `tar` |
| `scripts/veth-test.sh` | Virtual interfaces for local tests |

[ARCHITECTURE.md](ARCHITECTURE.md) covers the wire format, state machines, timeouts, memory
management and known edge cases in depth.

## Security

> [!CAUTION]
> Use raw-transfer only on a direct cable or a network where you trust every device.

- **No encryption.** Anyone who can capture the traffic can read the data.
- **No authentication.** A listening receiver accepts the first sender that announces itself, and frames can be forged.
- **No end-to-end checksum.** Integrity relies on the Ethernet CRC and on fragment tracking. For important data, compare `sha256sum` on both sides.
- **Avoid receiving folders as root.** Under `sudo`, `tar` restores the owners and permissions chosen by the sender.

File names from the network are sanitized, and `tar` runs without a shell.

## Limitations

- **Same Ethernet segment only.** Layer 2 frames do not cross routers.
- **No Wi-Fi.** Wireless interfaces are hidden, because most drivers do not carry custom frames reliably.
- **Folders need extra disk space.** The sender writes an uncompressed archive to its current directory; the receiver briefly holds both the archive and the extracted files.
- **One transfer at a time**, with no resume.

## Troubleshooting

| Symptom | What to do |
|---|---|
| "Network initialization error." | Run `setcap` again (each build removes it) or use `sudo`. |
| "No receiver found" | Check that the receiver shows "Listening", and that both interfaces are up and on the same segment. |
| Connects, then stays at 0% | A switch on the path probably drops jumbo frames. Connect the machines directly, or grant only `cap_net_raw` so the MTU stays unchanged. |
| "RX buffer only ...KB" | Add `cap_net_admin` or raise `net.core.rmem_max`. |
| Interface missing from the list | Restart the program after connecting it. Wi-Fi is hidden and at most 10 interfaces are shown. |
| MTU still 9000 after a crash | Restore it: `sudo ip link set <interface> mtu 1500`. |

For transfer statistics, set `RT_DEBUG_STATS` and redirect stderr:

```bash
RT_DEBUG_STATS=1 ./bin/raw-transfer 2> stats.log
```

## License

Released under the [GNU General Public License v3.0](LICENSE).
