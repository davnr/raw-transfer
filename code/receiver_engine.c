/*
 * File: receiver_engine.c
 * Description: Implements the Data Link layer receiving logic. It handles
 * incoming connection requests, Zero-Syscall file writing via memory mapping
 * (mmap), identifying missing fragments (NACK generation), and directory
 * extraction.
 *
 * Robustness model: every field coming from the wire (sequence numbers,
 * sizes, filenames) is validated before use, and the receiver keeps
 * answering the sender's completion polls so a lost OP_DONE frame can
 * never deadlock the transfer.
 */

#include "receiver_engine.h"
#include "system_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <sys/stat.h>

// NOTE ON PAGE FAULTING: an earlier version pre-faulted the file map with
// MADV_POPULATE_WRITE in 64MB windows. Measured cost: 50-60ms per window,
// synchronously, inside the receive path. During that pause the socket is
// not drained and the kernel drops frames, which then triggers a storm of
// retransmissions. Demand paging (one fault per 4KB, a few microseconds
// each) is spread over the transfer and is much cheaper overall, so the
// mapping is left to fault naturally.

// Static buffers for high-performance batch reception (recvmmsg)
static struct mmsghdr rx_msgs[BATCH_SIZE];
static struct iovec rx_iov[BATCH_SIZE];
static struct custom_frame rx_frames[BATCH_SIZE];
static struct sockaddr_ll remote_sll_arr[BATCH_SIZE];

// Upper bound of recvmmsg batches processed per tick: on a saturated link the
// socket queue may never look empty, so without a budget the drain loop would
// starve the UI, the NACK timers and the input handling.
#define RX_BATCH_BUDGET 64

// When the sender has been silent for a while, probe this many fragments
// past the high-water mark to recover the tail (including a lost EOF frame).
// Kept small: requesting the whole unsent file would flood the sender.
#define NACK_TAIL_PROBE 512

void receiver_engine_init(void) {
    memset(rx_msgs, 0, sizeof(rx_msgs));
    memset(rx_iov, 0, sizeof(rx_iov));
    memset(rx_frames, 0, sizeof(rx_frames));
    memset(remote_sll_arr, 0, sizeof(remote_sll_arr));

    for (int i = 0; i < BATCH_SIZE; i++) {
        rx_iov[i].iov_base = &rx_frames[i];
        rx_iov[i].iov_len = sizeof(struct custom_frame);

        rx_msgs[i].msg_hdr.msg_iov = &rx_iov[i];
        rx_msgs[i].msg_hdr.msg_iovlen = 1;
        rx_msgs[i].msg_hdr.msg_name = &remote_sll_arr[i];
        rx_msgs[i].msg_hdr.msg_namelen = sizeof(struct sockaddr_ll);
    }
}

// Transmits the final OP_DONE frame towards the sender.
static void send_done(AppContext *ctx) {
    struct custom_frame tx_done;
    memset(&tx_done, 0, sizeof(tx_done));
    memcpy(tx_done.dest_mac, ctx->target_mac, 6);
    memcpy(tx_done.src_mac, ctx->my_mac, 6);
    tx_done.ether_type = htons(CUSTOM_ETHERTYPE);
    tx_done.meta.opcode = OP_DONE;

    sendto(ctx->sock_fd, &tx_done, MIN_FRAME_LEN,
           0, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll));
}

// Copies a filename coming from the network into a safe, NUL-terminated
// buffer: path separators and control characters are neutralised so a
// hostile or buggy peer cannot craft traversal paths.
static void sanitize_filename(const char *in, char *out, size_t out_size) {
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j < out_size - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        out[j++] = (c == '/' || c == '\\' || c < 32) ? '_' : (char)c;
    }
    out[j] = '\0';

    if (out[0] == '\0' || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        snprintf(out, out_size, "unnamed");
    }
}

// Tells whether a PING describes the same transfer we accepted. The wire name
// is sanitized first, because original_filename holds the sanitized form.
static int ping_matches_transfer(const AppContext *ctx, const struct handshake_info *hi) {
    char name[sizeof(ctx->original_filename)];
    sanitize_filename(hi->filename, name, sizeof(name));

    return raw_ntoh64(hi->total_bytes) == ctx->total_bytes &&
           hi->is_dir == ctx->is_dir_transfer &&
           strcmp(name, ctx->original_filename) == 0;
}

// Transmits the PONG carrying the negotiated parameters.
static void send_pong(AppContext *ctx, const struct sockaddr_ll *to, socklen_t tolen) {
    struct custom_frame tx_frame;
    memset(&tx_frame, 0, sizeof(tx_frame));
    memcpy(tx_frame.dest_mac, ctx->target_mac, 6);
    memcpy(tx_frame.src_mac, ctx->my_mac, 6);
    tx_frame.ether_type = htons(CUSTOM_ETHERTYPE);
    tx_frame.meta.opcode = OP_PONG;

    struct handshake_response hr;
    hr.negotiated_mtu = htons((uint16_t)ctx->negotiated_mtu);
    hr.total_fragments = htonl(ctx->total_fragments);
    memcpy(tx_frame.payload, &hr, sizeof(struct handshake_response));

    sendto(ctx->sock_fd, &tx_frame, MIN_FRAME_LEN + sizeof(struct handshake_response),
           0, (const struct sockaddr *)to, tolen);
}

void receiver_engine_tick(AppContext *ctx) {
    // Stall detector: the gap between two ticks is the time the receive path
    // is NOT draining the socket (UI rendering, input handling, scheduling).
    if (ctx->state == STATE_RECEIVER_RECEIVING) {
        long long t = current_time_ms();
        if (ctx->dbg_last_tick_ms > 0) {
            long long gap = t - ctx->dbg_last_tick_ms;
            if (gap > ctx->dbg_max_tick_gap_ms) ctx->dbg_max_tick_gap_ms = gap;
        }
        ctx->dbg_last_tick_ms = t;
    }

    long long now = current_time_ms();
    long long t_phase = now;

    // ---------------------------------------------------------
    // STATE: WAITING PING / RECEIVING DATA
    // ---------------------------------------------------------
    if (ctx->state == STATE_RECEIVER_WAITING_PING || ctx->state == STATE_RECEIVER_RECEIVING) {

        // The loop condition re-checks the state after every batch: a PING
        // upgrades us to RECEIVING mid-drain, and a completed transfer
        // drops us out immediately. The budget bounds the work per tick so
        // the rest of the event loop keeps running at line rate.
        int budget = RX_BATCH_BUDGET;
        while ((ctx->state == STATE_RECEIVER_WAITING_PING ||
                ctx->state == STATE_RECEIVER_RECEIVING) && budget-- > 0) {
            // Read incoming frames in batches to heavily reduce CPU usage
            int vlen = recvmmsg(ctx->sock_fd, rx_msgs, BATCH_SIZE, MSG_DONTWAIT, NULL);
            if (vlen < 0) break; // Queue empty

            for (int i = 0; i < vlen; i++) {
                struct custom_frame *rx_frame = &rx_frames[i];
                size_t frame_len = rx_msgs[i].msg_len;
                socklen_t sll_len = rx_msgs[i].msg_hdr.msg_namelen;

                if (frame_len < MIN_FRAME_LEN) continue; // Truncated/garbage frame

                // Ensure the packet is part of our custom protocol
                if (ntohs(rx_frame->ether_type) == CUSTOM_ETHERTYPE) {

                    // --- HANDSHAKE: PING RECEIVED ---
                    if (ctx->state == STATE_RECEIVER_WAITING_PING && rx_frame->meta.opcode == OP_PING) {
                        if (frame_len < MIN_FRAME_LEN + sizeof(struct handshake_info)) continue;

                        memcpy(ctx->target_mac, rx_frame->src_mac, 6);

                        struct handshake_info *hi = (struct handshake_info *)rx_frame->payload;
                        ctx->total_bytes = raw_ntoh64(hi->total_bytes);
                        uint16_t sender_mtu = ntohs(hi->sender_mtu);
                        ctx->is_dir_transfer = hi->is_dir;
                        sanitize_filename(hi->filename, ctx->original_filename, sizeof(ctx->original_filename));

                        if (ctx->is_dir_transfer) {
                            snprintf(ctx->target_path, sizeof(ctx->target_path), "recv_%s.tar", ctx->original_filename);
                        } else {
                            snprintf(ctx->target_path, sizeof(ctx->target_path), "recv_%s", ctx->original_filename);
                        }

                        // Determine the safest MTU (minimum between sender and receiver)
                        ctx->negotiated_mtu = (sender_mtu < ctx->local_mtu) ? sender_mtu : ctx->local_mtu;
                        ctx->neg_payload_size = ctx->negotiated_mtu - sizeof(struct file_meta);
                        if (ctx->neg_payload_size > MAX_JUMBO_PAYLOAD) {
                            ctx->neg_payload_size = MAX_JUMBO_PAYLOAD;
                        }
                        if (ctx->neg_payload_size < 64) {
                            // Defensive: a bogus MTU would corrupt every offset calculation.
                            ctx->state = STATE_ERROR;
                            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: invalid MTU proposed by sender.");
                            break;
                        }

                        // Calculate fragments in 64 bits (quotient + remainder, so a
                        // huge size cannot wrap). The announced size is untrusted and
                        // sizes both the bitmap and the 32-bit sequence space.
                        uint64_t payload = (uint64_t)ctx->neg_payload_size;
                        uint64_t fragments = ctx->total_bytes / payload +
                                             (ctx->total_bytes % payload != 0);
                        if (fragments >= UINT32_MAX) {
                            ctx->state = STATE_ERROR;
                            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: announced file is too large.");
                            break;
                        }
                        ctx->total_fragments = (uint32_t)fragments;

                        ctx->receiver_mode = 1;
                        ctx->highest_seq = 0;
                        ctx->first_missing = 1;
                        ctx->sender_eof_seen = 0;
                        ctx->processed_bytes = 0;
                        ctx->last_nack_ms = now;    // First NACK round 200ms after start
 
                        if (ctx->total_bytes == 0) {
                            // Degenerate case: an empty file. Nothing to map or receive.
                            ctx->bitmap = NULL;
                            ctx->file_map = NULL;
                            ctx->total_fragments = 0;

                            ctx->file_fd = open(ctx->target_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
                            if (ctx->file_fd < 0) {
                                ctx->state = STATE_ERROR;
                                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: cannot create '%s'.", ctx->target_path);
                            } else {
                                close(ctx->file_fd);
                                ctx->file_fd = -1;

                                send_pong(ctx, &remote_sll_arr[i], sll_len);
                                send_done(ctx);

                                if (ctx->is_dir_transfer) {
                                    // An empty archive is meaningless: remove it.
                                    unlink(ctx->target_path);
                                    ctx->target_path[0] = '\0';
                                }

                                ctx->state = STATE_DONE;
                                snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                                         "Empty %s '%s' received! Press [ENTER] to continue.",
                                         ctx->is_dir_transfer ? "folder" : "file", ctx->original_filename);
                            }
                        } else {
                            // Reserve the disk blocks up front and map the file to RAM.
                            // A sparse file would raise SIGBUS on a full disk while
                            // being written through the mapping.
                            ctx->bitmap = calloc(ctx->total_fragments + 1, sizeof(uint8_t));
                            ctx->file_fd = open(ctx->target_path, O_RDWR | O_CREAT | O_TRUNC, 0644);

                            int setup_ok = (ctx->bitmap != NULL) && (ctx->file_fd >= 0) &&
                                           (posix_fallocate(ctx->file_fd, 0, (off_t)ctx->total_bytes) == 0);
                            if (setup_ok) {
                                ctx->file_map = mmap(NULL, ctx->total_bytes, PROT_READ | PROT_WRITE,
                                                     MAP_SHARED, ctx->file_fd, 0);
                                setup_ok = (ctx->file_map != MAP_FAILED);
                            }

                            if (!setup_ok) {
                                // Disk full or permissions problem: fail cleanly and
                                // never leave a corrupt partial file behind.
                                if (ctx->file_map == MAP_FAILED) ctx->file_map = NULL;
                                if (ctx->file_fd >= 0) { close(ctx->file_fd); ctx->file_fd = -1; }
                                if (ctx->bitmap != NULL) { free(ctx->bitmap); ctx->bitmap = NULL; }
                                unlink(ctx->target_path);
                                ctx->state = STATE_ERROR;
                                snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                                         "Error: cannot create '%s' (disk full or permission denied).", ctx->target_path);
                            } else {
                                send_pong(ctx, &remote_sll_arr[i], sll_len);

                                ctx->last_data_ms = now;
                                ctx->state = STATE_RECEIVER_RECEIVING;
                                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Receiving data...");
                            }
                        }
                    }

                    // --- DUPLICATE PING WHILE RECEIVING ---
                    // Our PONG may have been dropped: if the request matches the
                    // transfer in progress, re-answer it (idempotent handshake)
                    // so the sender's PING retry can actually succeed.
                    else if (ctx->state == STATE_RECEIVER_RECEIVING && rx_frame->meta.opcode == OP_PING) {
                        if (frame_len < MIN_FRAME_LEN + sizeof(struct handshake_info)) continue;

                        struct handshake_info *hi = (struct handshake_info *)rx_frame->payload;
                        if (ping_matches_transfer(ctx, hi)) {
                            send_pong(ctx, &remote_sll_arr[i], sll_len);
                        }
                    }

                    // --- DATA FRAGMENT RECEIVED ---
                    else if (ctx->state == STATE_RECEIVER_RECEIVING && rx_frame->meta.opcode == OP_DATA) {
                        uint32_t seq = ntohl(rx_frame->meta.seq_num);
                        uint16_t payload_size = ntohs(rx_frame->meta.data_size);

                        // Any protocol DATA frame (even a malformed one) proves
                        // the sender is alive: refresh the timeout.
                        ctx->last_data_ms = now;

                        if (frame_len < MIN_FRAME_LEN + payload_size) continue; // Truncated fragment

                        // Validate the fragment against the negotiated layout.
                        if (seq >= 1 && seq <= ctx->total_fragments) {
                            if (ctx->bitmap[seq] != 0) {
                                ctx->dbg_dup_frames++;
                                continue;
                            }
                            uint64_t offset = (uint64_t)(seq - 1) * (uint64_t)ctx->neg_payload_size;
                            uint64_t remaining = ctx->total_bytes - offset;
                            uint64_t expected = (remaining < (uint64_t)ctx->neg_payload_size)
                                                ? remaining : (uint64_t)ctx->neg_payload_size;

                            if (payload_size == expected) {
                                // ZERO-SYSCALL: Copy directly from the network socket
                                // buffer into RAM-mapped file memory. The kernel will
                                // quietly write it to disk in the background.
                                memcpy(ctx->file_map + offset, rx_frame->payload, payload_size);

                                ctx->bitmap[seq] = 1;
                                ctx->processed_bytes += payload_size;
                                if (seq > ctx->highest_seq) ctx->highest_seq = seq;
                                if (rx_frame->meta.is_eof && seq == ctx->total_fragments) {
                                    ctx->sender_eof_seen = 1;
                                }

                                // Check if the entire file has been successfully reconstructed
                                if (ctx->processed_bytes >= ctx->total_bytes) {
                                    send_done(ctx);

                                    // Unmap memory safely
                                    if (ctx->file_map != NULL && ctx->file_map != MAP_FAILED) {
                                        munmap(ctx->file_map, ctx->total_bytes);
                                        ctx->file_map = NULL;
                                    }
                                    if (ctx->file_fd >= 0) {
                                        close(ctx->file_fd);
                                        ctx->file_fd = -1;
                                    }

                                    if (ctx->is_dir_transfer) {
                                        ctx->state = STATE_RECEIVER_EXTRACTING;
                                        snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Reconstructing folder (safe mode)...");
                                    } else {
                                        ctx->state = STATE_DONE;
                                        snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                                                 "File '%s' received! Press [ENTER] to continue.", ctx->original_filename);
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }

        // ---------------------------------------------------------
        // MISSING FRAGMENTS DETECTION (NACK Generation)
        // ---------------------------------------------------------
        {
            long long t_drain = current_time_ms();
            if (t_drain - t_phase > ctx->dbg_max_drain_ms)
                ctx->dbg_max_drain_ms = t_drain - t_phase;
            t_phase = t_drain;
        }
        // Because UDP/Raw frames get dropped easily, we must actively ask
        // the sender to re-transmit the packets that didn't arrive.
        if (ctx->state == STATE_RECEIVER_RECEIVING) {
            now = current_time_ms(); // Re-read the clock: the drain above may have taken a while

            // Deadlock prevention: if the sender died mid-transfer, fail
            // cleanly instead of NACKing into the void forever.
            if (now - ctx->last_data_ms >= 30000) {
                if (ctx->file_map != NULL && ctx->file_map != MAP_FAILED) {
                    munmap(ctx->file_map, ctx->total_bytes);
                    ctx->file_map = NULL;
                }
                if (ctx->file_fd >= 0) { close(ctx->file_fd); ctx->file_fd = -1; }
                if (ctx->bitmap != NULL) { free(ctx->bitmap); ctx->bitmap = NULL; }
                if (strlen(ctx->target_path) > 0) {
                    unlink(ctx->target_path); // A partial file with holes is corrupt: discard it
                    ctx->target_path[0] = '\0';
                }
                ctx->state = STATE_ERROR;
                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Sender stopped responding. Incomplete file discarded.");
            }
            else {
                // Clock-based pacing: a NACK round at most every 200ms. The old
                // per-iteration counter silently scaled the NACK rate with the
                // link speed, flooding the network on fast transfers.
                if (now - ctx->last_nack_ms >= 200) {
                    ctx->last_nack_ms = now;
                    struct custom_frame nack_frame;
                    memset(&nack_frame, 0, sizeof(nack_frame));
                    memcpy(nack_frame.dest_mac, ctx->target_mac, 6);
                    memcpy(nack_frame.src_mac, ctx->my_mac, 6);
                    nack_frame.ether_type = htons(CUSTOM_ETHERTYPE);
                    nack_frame.meta.opcode = OP_NACK;

                    struct nack_payload *np = (struct nack_payload *)nack_frame.payload;
                    int cnt = 0;
                    int total_requested = 0;

                    // How far to scan. Fragments above the high-water mark have
                    // probably not been sent yet: asking for them only wastes
                    // bandwidth (the sender used to answer them late, all at
                    // once, creating a retransmission storm). Once the sender
                    // signalled EOF we know everything was sent, so scan it all.
                    // If it merely went silent, probe a small window past the
                    // high-water mark to recover a possibly lost tail/EOF frame.
                    uint32_t scan_end;
                    if (ctx->sender_eof_seen) {
                        scan_end = ctx->total_fragments;
                    } else {
                        scan_end = ctx->highest_seq;
                        if (now - ctx->last_data_ms >= 1000) {
                            uint32_t extra = ctx->total_fragments - ctx->highest_seq;
                            if (extra > NACK_TAIL_PROBE) extra = NACK_TAIL_PROBE;
                            scan_end += extra;
                        }
                    }

                    // Skip the contiguous prefix already received, so a round
                    // does not rescan the whole file while the socket waits.
                    while (ctx->first_missing <= ctx->total_fragments &&
                           ctx->bitmap[ctx->first_missing] != 0) {
                        ctx->first_missing++;
                    }

                    // Scan the bitmap to find missing IDs
                    for (uint32_t i = ctx->first_missing; i <= scan_end; i++) {
                        if (ctx->bitmap[i] == 0) {
                            np->sequences[cnt++] = htonl(i);
                            total_requested++;

                            // Send the NACK payload when full
                            if (cnt == 349) {
                                np->count = htons((uint16_t)cnt);
                                sendto(ctx->sock_fd, &nack_frame,
                                       MIN_FRAME_LEN + sizeof(uint16_t) + (size_t)cnt * sizeof(uint32_t),
                                       0, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll));
                                cnt = 0;
                                usleep(50); // Tiny pause
                            }
                            if (total_requested >= 5000) break; // Request a max of 5000 fragments per cycle
                        }
                    }

                    // Send remaining requested fragments
                    if (cnt > 0) {
                        np->count = htons((uint16_t)cnt);
                        sendto(ctx->sock_fd, &nack_frame,
                               MIN_FRAME_LEN + sizeof(uint16_t) + (size_t)cnt * sizeof(uint32_t),
                               0, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll));
                    }

                    if (total_requested > 0) {
                        ctx->dbg_nack_requested += (uint64_t)total_requested;
                        ctx->dbg_nack_rounds++;
                        snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                                 "Recovering %d fragments...", total_requested);
                    } else if (strncmp(ctx->status_msg, "Recovering", 10) == 0) {
                        // The holes were filled: never leave a stale message.
                        snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Receiving data...");
                    }
                }
            }
        }
        {
            long long t_nack = current_time_ms();
            if (t_nack - t_phase > ctx->dbg_max_nack_ms)
                ctx->dbg_max_nack_ms = t_nack - t_phase;
        }
    }

    // ---------------------------------------------------------
    // STATE: DONE (Receiver role)
    // The receiver answers OP_DONE_REQ polls so the sender never hangs if
    // our final OP_DONE frame was dropped on the wire.
    // ---------------------------------------------------------
    if (ctx->state == STATE_DONE && ctx->receiver_mode) {
        while (1) {
            unsigned char buffer[65536];
            struct sockaddr_ll from;
            socklen_t from_len = sizeof(from);
            ssize_t rx_size = recvfrom(ctx->sock_fd, buffer, sizeof(buffer), MSG_DONTWAIT,
                                       (struct sockaddr *)&from, &from_len);
            if (rx_size < 0) break;
            if ((size_t)rx_size < MIN_FRAME_LEN) continue;

            struct custom_frame *rx_frame = (struct custom_frame *)buffer;
            if (ntohs(rx_frame->ether_type) != CUSTOM_ETHERTYPE) continue;

            if (rx_frame->meta.opcode == OP_DONE_REQ) {
                send_done(ctx); // Re-confirm: the first OP_DONE may have been dropped
            }
            // An empty file completes on the first PING: if that PONG was lost
            // the sender is still pinging. Only for empty files: any other
            // repeated PING is a new transfer, which must not be confirmed.
            else if (rx_frame->meta.opcode == OP_PING && ctx->total_bytes == 0 &&
                     (size_t)rx_size >= MIN_FRAME_LEN + sizeof(struct handshake_info) &&
                     memcmp(rx_frame->src_mac, ctx->target_mac, 6) == 0 &&
                     ping_matches_transfer(ctx, (const struct handshake_info *)rx_frame->payload)) {
                send_pong(ctx, &from, from_len);
                send_done(ctx);
            }
        }
    }

    // ---------------------------------------------------------
    // STATE: EXTRACTING (For Directory Transfers)
    // ---------------------------------------------------------
    if (ctx->state == STATE_RECEIVER_EXTRACTING) {
        static int skipped_frames_recv = 0;
        if (skipped_frames_recv++ > 2) {
            skipped_frames_recv = 0;
            char recv_dir[512];
            snprintf(recv_dir, sizeof(recv_dir), "recv_%s", ctx->original_filename);
            mkdir(recv_dir, 0755);

            // Secure extraction bypassing shell. The name comes from the network:
            // without the leading "./" tar would read "recv_host:x.tar" as an
            // archive on a remote host and try to connect to it.
            char archive_path[sizeof(ctx->target_path) + 2];
            snprintf(archive_path, sizeof(archive_path), "./%s", ctx->target_path);
            char *const tar_args[] = {"tar", "-xf", archive_path, "-C", recv_dir, "--strip-components=1", NULL};
            if (execute_tar_safe(tar_args) == 0) {
                unlink(ctx->target_path); // Remove the temp archive
                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Folder extracted! (%s/) Press [ENTER].", recv_dir);
            } else {
                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error extracting archive. Press [ENTER].");
            }
            ctx->state = STATE_DONE;
        }
    }
}
