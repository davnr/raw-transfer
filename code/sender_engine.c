/*
 * File: sender_engine.c
 * Description: Implements the Data Link layer sending logic. It handles
 * file archiving, handshake (PING/PONG), batch transmission of jumbo frames,
 * and reliable retransmission based on receiver NACKs.
 *
 * Reliability model: control frames (PING, OP_DONE) are retransmitted on
 * timeouts so that a single dropped frame can never deadlock a transfer.
 *
 * Performance model: the payload is read ONCE per batch with pread() into a
 * staging buffer and sent with 2-iovec scatter-gather (header + payload), so
 * user space never clears or copies the ~9KB payload per frame.
 */

#include "sender_engine.h"
#include "system_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <libgen.h>

// Wire header actually transmitted per frame: Ethernet header + file metadata.
// Keeping it separate from the payload lets us send with a 2-iovec
// scatter-gather so the payload is never copied or cleared in user space.
struct tx_header {
    unsigned char dest_mac[6];
    unsigned char src_mac[6];
    unsigned short ether_type;
    struct file_meta meta;
} __attribute__((packed));

// Static buffers for high-performance batch transmission (sendmmsg)
// Kept static to avoid bloating the stack or the AppContext.
static struct mmsghdr tx_msgs[BATCH_SIZE];
static struct iovec tx_iov[BATCH_SIZE * 2];      // 2 iovecs per frame: header + payload
static struct tx_header tx_hdrs[BATCH_SIZE];     // 22 bytes each instead of 9KB frames
// One pread() per batch lands here (~2.3MB with jumbo frames).
static unsigned char staging_buf[BATCH_SIZE * MAX_JUMBO_PAYLOAD];

void sender_engine_init(void) {
    memset(tx_msgs, 0, sizeof(tx_msgs));
    memset(tx_iov, 0, sizeof(tx_iov));
    memset(tx_hdrs, 0, sizeof(tx_hdrs));
    memset(staging_buf, 0, sizeof(staging_buf));
}

// Builds and transmits the broadcast PING carrying the transfer metadata.
static void send_ping(AppContext *ctx) {
    struct custom_frame ping;
    memset(&ping, 0, sizeof(ping));
    memset(ping.dest_mac, 0xFF, 6); // Broadcast MAC to find the receiver
    memcpy(ping.src_mac, ctx->my_mac, 6);
    ping.ether_type = htons(CUSTOM_ETHERTYPE);
    ping.meta.opcode = OP_PING;

    struct handshake_info hi;
    hi.total_bytes = raw_hton64(ctx->total_bytes); // Full 64-bit byte order conversion
    hi.sender_mtu = htons((uint16_t)ctx->local_mtu);
    hi.is_dir = ctx->is_dir_transfer;
    snprintf(hi.filename, sizeof(hi.filename), "%s", ctx->original_filename);

    memcpy(ping.payload, &hi, sizeof(struct handshake_info));
    sendto(ctx->sock_fd, &ping, MIN_FRAME_LEN + sizeof(struct handshake_info),
           0, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll));
}

// Asks the receiver to re-confirm completion. Sent when the receiver goes
// silent, which usually means our final OP_DONE was dropped on the wire.
static void send_done_request(AppContext *ctx) {
    struct custom_frame req;
    memset(&req, 0, sizeof(req));
    memcpy(req.dest_mac, ctx->target_mac, 6);
    memcpy(req.src_mac, ctx->my_mac, 6);
    req.ether_type = htons(CUSTOM_ETHERTYPE);
    req.meta.opcode = OP_DONE_REQ;

    sendto(ctx->sock_fd, &req, MIN_FRAME_LEN,
           0, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll));
}

// Frames handed to the kernel per tick. A burst larger than the receiver's
// socket buffer just gets dropped by the peer (veth has no backpressure), so
// this stays well below a typical 8-32MB receive buffer.
#define TX_FRAMES_PER_TICK 256

// Upper bound of retransmitted frames per tick. NACKs are now handled while
// the transfer is still running; this keeps a burst of recovery traffic from
// starving the forward path (and the UI) on a slow link.
#define RETX_BUDGET_PER_TICK 1024

// Best-effort retransmission of the fragments listed in a NACK (sequences in
// network byte order). Payloads are fetched with pread into the staging
// buffer and sent in sendmmsg batches: a failure is not fatal, the receiver
// simply asks again on its next NACK round. Returns how many frames were sent.
static int retransmit_fragments(AppContext *ctx, const uint32_t *net_seqs,
                                uint16_t count, int budget) {
    int resent = 0;

    for (uint16_t base = 0; base < count; ) {
        int want = (int)count - (int)base;
        if (want > BATCH_SIZE) want = BATCH_SIZE;
        if (want > budget - resent) want = budget - resent;
        if (want <= 0) break;
        int built = 0;

        for (int i = 0; i < want; i++) {
            uint32_t seq = ntohl(net_seqs[base + i]);
            if (seq < 1 || seq > ctx->total_fragments) continue; // Never trust the wire
            // Fragments at or past `sequence` have not been sent yet: a NACK
            // for them is stale (it was produced while we were still bursting).
            if (seq >= ctx->sequence) continue;

            off_t offset = (off_t)(seq - 1) * (off_t)ctx->neg_payload_size;
            ssize_t bytes_read = pread(ctx->file_fd,
                                       staging_buf + (size_t)built * (size_t)ctx->neg_payload_size,
                                       ctx->neg_payload_size, offset);
            if (bytes_read <= 0) continue; // Unreadable chunk: receiver will re-request

            struct tx_header *h = &tx_hdrs[built];
            memcpy(h->dest_mac, ctx->target_mac, 6);
            memcpy(h->src_mac, ctx->my_mac, 6);
            h->ether_type = htons(CUSTOM_ETHERTYPE);
            h->meta.opcode = OP_DATA;
            h->meta.seq_num = htonl(seq);
            h->meta.data_size = htons((uint16_t)bytes_read);
            h->meta.is_eof = (seq == ctx->total_fragments) ? 1 : 0;

            tx_iov[2 * built].iov_base = h;
            tx_iov[2 * built].iov_len = sizeof(struct tx_header);
            tx_iov[2 * built + 1].iov_base = staging_buf + (size_t)built * (size_t)ctx->neg_payload_size;
            tx_iov[2 * built + 1].iov_len = (size_t)bytes_read;

            tx_msgs[built].msg_hdr.msg_iov = &tx_iov[2 * built];
            tx_msgs[built].msg_hdr.msg_iovlen = 2;
            tx_msgs[built].msg_hdr.msg_name = &ctx->sll;
            tx_msgs[built].msg_hdr.msg_namelen = sizeof(ctx->sll);
            built++;
        }

        if (built > 0) {
            sendmmsg(ctx->sock_fd, tx_msgs, built, 0);
            resent += built;
        }

        base += (uint16_t)want;
    }

    return resent;
}

// Drains pending control frames and answers NACKs, up to `budget`
// retransmitted frames. Used both while sending (so NACKs do not pile up in
// the socket and get executed all at once at the end) and while waiting for
// the final OP_DONE. Returns 1 if OP_DONE was received.
static int drain_control(AppContext *ctx, int budget) {
    long long now = current_time_ms();
    int done = 0;
    int used = 0;

    // Bounded per tick: the socket also carries all the traffic of the
    // interface, so an unbounded drain could starve the caller.
    for (int frames = 0; frames < 256; frames++) {
        unsigned char buffer[65536];
        ssize_t rx_size = recvfrom(ctx->sock_fd, buffer, sizeof(buffer), MSG_DONTWAIT, NULL, NULL);
        if (rx_size < 0) break;

        if ((size_t)rx_size < MIN_FRAME_LEN) continue;

        struct custom_frame *rx_frame = (struct custom_frame *)buffer;
        if (ntohs(rx_frame->ether_type) != CUSTOM_ETHERTYPE) continue;

        if (rx_frame->meta.opcode == OP_NACK) {
            if ((size_t)rx_size < MIN_FRAME_LEN + sizeof(uint16_t)) continue;

            ctx->last_control_ms = now;
            ctx->control_retries = 0;

            struct nack_payload *np = (struct nack_payload *)rx_frame->payload;
            uint16_t nack_count = ntohs(np->count);
            if (nack_count > 349) nack_count = 349; // Never trust the wire

            if ((size_t)rx_size < MIN_FRAME_LEN + sizeof(uint16_t) +
                                  (size_t)nack_count * sizeof(uint32_t)) continue;

            // np->sequences lives inside a packed frame: the compiler cannot
            // prove its alignment, so copy it to an aligned local buffer.
            uint32_t seqs[349];
            memcpy(seqs, np->sequences, (size_t)nack_count * sizeof(uint32_t));

            if (used < budget) {
                used += retransmit_fragments(ctx, seqs, nack_count, budget - used);
            } else {
                // Budget exhausted for this tick: leave the remaining NACK
                // frames queued in the socket instead of consuming and
                // discarding them. Reading past the budget silently dropped
                // the receiver's requests, which were then re-sent only on
                // its next NACK round (200ms pacing): recovery crawled at
                // budget/200ms (~45MB/s) while the socket kept draining.
                // Stopping here defers the pending requests to the very next
                // tick (16ms), keeping recovery ~12x faster.
                break;
            }
        }
        else if (rx_frame->meta.opcode == OP_DONE) {
            done = 1;
        }
    }

    return done;
}

void sender_engine_tick(AppContext *ctx) {
    long long now = current_time_ms();

    // ---------------------------------------------------------
    // STATE: SENDER ARCHIVING (For Directory Transfers)
    // ---------------------------------------------------------
    if (ctx->state == STATE_SENDER_ARCHIVING) {
        static int skipped_frames = 0;
        // Skip a few frames to let the UI render the "Compressing..." message
        if (skipped_frames++ > 2) {
            skipped_frames = 0;
            char *p1 = strdup(ctx->target_path);
            char *p2 = strdup(ctx->target_path);
            if (p1 == NULL || p2 == NULL) {
                free(p1); free(p2);
                ctx->state = STATE_ERROR;
                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: out of memory.");
                return;
            }
            char *d_name = dirname(p1);
            char *b_name = basename(p2);

            snprintf(ctx->temp_tar_path, sizeof(ctx->temp_tar_path), "./%s_transfer.tar", b_name);

            // Secure execution bypassing shell to prevent Shell Injection.
            // The leading "./" stops tar from reading "a:b.tar" as host:file,
            // and "--" stops it from reading a folder named "-x" as an option.
            char *const tar_args[] = {"tar", "-cf", ctx->temp_tar_path, "-C", d_name, "--", b_name, NULL};
            if (execute_tar_safe(tar_args) != 0) {
                ctx->state = STATE_ERROR;
                snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: failed to create tar archive.");
            } else {
                ctx->file_fd = open(ctx->temp_tar_path, O_RDONLY);
                if (ctx->file_fd < 0) {
                    ctx->state = STATE_ERROR;
                    snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: Cannot read tar archive.");
                } else {
                    ctx->total_bytes = lseek(ctx->file_fd, 0, SEEK_END);
                    lseek(ctx->file_fd, 0, SEEK_SET);
                    ctx->state = STATE_SENDER_SENDING_PING;
                    snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Archive ready. Searching for receiver...");
                }
            }
            free(p1); free(p2);
        }
    }

    // ---------------------------------------------------------
    // STATE: SENDING PING (Handshake Initiation)
    // ---------------------------------------------------------
    else if (ctx->state == STATE_SENDER_SENDING_PING) {
        send_ping(ctx);
        ctx->last_control_ms = now;
        ctx->control_retries = 0;
        ctx->state = STATE_SENDER_WAITING_PONG;
    }

    // ---------------------------------------------------------
    // STATE: WAITING PONG (Handshake Response)
    // ---------------------------------------------------------
    else if (ctx->state == STATE_SENDER_WAITING_PONG) {
        // Drain every pending frame: the socket sees ALL traffic of the
        // interface, so a single recvfrom per tick could starve the PONG.
        while (1) {
            unsigned char buffer[65536];
            ssize_t rx_size = recvfrom(ctx->sock_fd, buffer, sizeof(buffer), MSG_DONTWAIT, NULL, NULL);
            if (rx_size < 0) break; // Queue empty

            if ((size_t)rx_size < MIN_FRAME_LEN + sizeof(struct handshake_response)) continue; // Truncated frame

            struct custom_frame *rx_frame = (struct custom_frame *)buffer;

            // Verify correct ethertype and opcode
            if (ntohs(rx_frame->ether_type) == CUSTOM_ETHERTYPE && rx_frame->meta.opcode == OP_PONG) {
                struct handshake_response *hr = (struct handshake_response *)rx_frame->payload;

                // Finalize network parameters based on receiver's capabilities
                ctx->negotiated_mtu = ntohs(hr->negotiated_mtu);
                ctx->total_fragments = ntohl(hr->total_fragments);

                ctx->neg_payload_size = ctx->negotiated_mtu - sizeof(struct file_meta);
                if (ctx->neg_payload_size > MAX_JUMBO_PAYLOAD) {
                    ctx->neg_payload_size = MAX_JUMBO_PAYLOAD;
                }
                if (ctx->neg_payload_size < 64) {
                    // Defensive: a bogus MTU would corrupt every offset calculation.
                    ctx->state = STATE_ERROR;
                    snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: invalid MTU negotiated by receiver.");
                    break;
                }

                // Lock onto receiver's MAC address to switch from Broadcast to Unicast
                memcpy(ctx->target_mac, rx_frame->src_mac, 6);
                ctx->sequence = 1;
                ctx->processed_bytes = 0;

                if (ctx->total_fragments == 0) {
                    // Empty file: nothing to transmit, go straight to the completion check.
                    ctx->last_control_ms = now;
                    ctx->control_retries = 0;
                    ctx->state = STATE_SENDER_WAITING_NACK;
                    snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Integrity check in progress...");
                } else {
                    ctx->last_control_ms = now; // Baseline for the stall timeout
                    ctx->state = STATE_SENDER_TRANSFERRING;
                    snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Transfer in progress...");
                }
                break;
            }
        }

        // A broadcast PING or the unicast PONG may be dropped on a lossy link:
        // keep retransmitting the PING until a receiver answers or we give up.
        if (ctx->state == STATE_SENDER_WAITING_PONG && now - ctx->last_control_ms >= 500) {
            send_ping(ctx);
            ctx->last_control_ms = now;
            if (++ctx->control_retries > 20) { // ~10 seconds of searching
                ctx->state = STATE_ERROR;
                snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                         "No receiver found on %s. Press [ENTER] to continue.", ctx->active_interface);
            }
        }
    }

    // ---------------------------------------------------------
    // STATE: TRANSFERRING (High-Speed Data Loop)
    // ---------------------------------------------------------
    else if (ctx->state == STATE_SENDER_TRANSFERRING) {
        int sent_this_cycle = 0;
        uint8_t eof_reached = 0;
        uint8_t transfer_error = 0;

        // Inner loop: send whole batches per iteration to saturate the link
        // without freezing the UI. Exits on backpressure or EOF. The budget is
        // deliberately modest: the caller drains NACKs between ticks, so a
        // single tick must not monopolise the process for seconds.
        while (sent_this_cycle < TX_FRAMES_PER_TICK && !eof_reached && !transfer_error) {
            uint32_t remaining = ctx->total_fragments - (ctx->sequence - 1);
            if (remaining == 0) { // Defensive: every fragment already confirmed out
                eof_reached = 1;
                break;
            }

            int want = (remaining < BATCH_SIZE) ? (int)remaining : BATCH_SIZE;

            // ONE pread() for the whole batch instead of one read() per frame.
            // The batch offset is derived from the sequence number, exactly
            // like the NACK retransmission path does.
            uint64_t batch_offset = (uint64_t)(ctx->sequence - 1) * (uint64_t)ctx->neg_payload_size;
            // Bytes this batch must deliver: a full batch's worth, or whatever
            // is left of the file for the final (short) batch. A short read
            // below this means the file shrank below the announced size.
            uint64_t batch_expected = (uint64_t)want * (uint64_t)ctx->neg_payload_size;
            uint64_t file_remaining = ctx->total_bytes - batch_offset;
            if (file_remaining < batch_expected) batch_expected = file_remaining;

            ssize_t got = pread(ctx->file_fd, staging_buf,
                                (size_t)want * (size_t)ctx->neg_payload_size, (off_t)batch_offset);

            if (got <= 0 || (uint64_t)got < batch_expected) {
                // File shrank below the announced size, or I/O error: fail
                // cleanly instead of spinning forever on an empty batch.
                transfer_error = 1;
                break;
            }

            // Frame layout: `full` full-size frames plus an optional trailing
            // short frame (the last fragment of the file).
            int full = (int)((size_t)got / (size_t)ctx->neg_payload_size);
            size_t rem = (size_t)got % (size_t)ctx->neg_payload_size;
            int n = full + (rem > 0 ? 1 : 0);

            uint8_t eof_built = 0;
            for (int i = 0; i < n; i++) {
                size_t size = (i == full && rem > 0) ? rem : (size_t)ctx->neg_payload_size;
                uint32_t seq = ctx->sequence + (uint32_t)i;

                // Build only the 22-byte header: no 9KB memset, no payload copy.
                struct tx_header *h = &tx_hdrs[i];
                memcpy(h->dest_mac, ctx->target_mac, 6);
                memcpy(h->src_mac, ctx->my_mac, 6);
                h->ether_type = htons(CUSTOM_ETHERTYPE);
                h->meta.opcode = OP_DATA;
                h->meta.seq_num = htonl(seq);
                h->meta.data_size = htons((uint16_t)size);
                h->meta.is_eof = (seq == ctx->total_fragments) ? 1 : 0;
                if (h->meta.is_eof) eof_built = 1;

                tx_iov[2 * i].iov_base = h;
                tx_iov[2 * i].iov_len = sizeof(struct tx_header);
                tx_iov[2 * i + 1].iov_base = staging_buf + (size_t)i * (size_t)ctx->neg_payload_size;
                tx_iov[2 * i + 1].iov_len = size;

                tx_msgs[i].msg_hdr.msg_iov = &tx_iov[2 * i];
                tx_msgs[i].msg_hdr.msg_iovlen = 2;
                tx_msgs[i].msg_hdr.msg_name = &ctx->sll;
                tx_msgs[i].msg_hdr.msg_namelen = sizeof(ctx->sll);
            }

            // Check how many packets the hardware ACTUALLY accepted
            int sent = sendmmsg(ctx->sock_fd, tx_msgs, n, 0);
            if (sent < 0) sent = 0; // Usually ENOBUFS/EAGAIN; the stall timeout catches the rest
            if (sent > 0) ctx->last_control_ms = now;

            // Frames are confirmed in order: advance only what went out.
            ctx->sequence += (uint32_t)sent;
            sent_this_cycle += sent;

            // processed_bytes is the sum of the sizes of frames [1, sequence-1],
            // recomputed instead of incremented so it can never drift.
            uint64_t done = (uint64_t)(ctx->sequence - 1) * (uint64_t)ctx->neg_payload_size;
            ctx->processed_bytes = (done > ctx->total_bytes) ? ctx->total_bytes : done;

            if (sent < n) {
                // Backpressure: yield this tick so the kernel can drain the NIC
                // queue to the wire. The next tick resumes from
                // (sequence-1)*payload, rebuilding only the unsent frames.
                break;
            }

            if (eof_built) eof_reached = 1;
        }

        if (transfer_error) {
            ctx->state = STATE_ERROR;
            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: file became unreadable during transfer.");
        } else if (eof_reached) {
            ctx->last_control_ms = now;
            ctx->control_retries = 0;
            ctx->state = STATE_SENDER_WAITING_NACK;
            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Integrity check in progress...");
        } else if (now - ctx->last_control_ms >= 30000) {
            // Nothing has left the interface for 30s (link down or removed):
            // give up instead of busy-looping forever.
            ctx->state = STATE_ERROR;
            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Error: cannot send on %s. Transfer aborted.", ctx->active_interface);
        } else {
            // Answer NACKs while the forward path is still running. If we left
            // them in the socket, they would all be executed at the end of the
            // transfer: a retransmission storm that saturates the link, causes
            // fresh drops and never lets the receiver catch up.
            drain_control(ctx, RETX_BUDGET_PER_TICK);
        }
    }

    // ---------------------------------------------------------
    // STATE: WAITING NACK (Reliability / Retransmission)
    // ---------------------------------------------------------
    else if (ctx->state == STATE_SENDER_WAITING_NACK) {
        if (drain_control(ctx, RETX_BUDGET_PER_TICK)) {
            ctx->state = STATE_DONE;
            snprintf(ctx->status_msg, sizeof(ctx->status_msg), "Transfer complete! Press [ENTER] to continue.");
        }

        // Deadlock prevention: if the receiver went silent (typically because
        // our final OP_DONE was dropped), explicitly ask it to re-confirm.
        if (ctx->state == STATE_SENDER_WAITING_NACK &&
            now - ctx->last_control_ms >= 1000) {
            send_done_request(ctx);
            ctx->last_control_ms = now;
            if (++ctx->control_retries > 120) { // ~60s with no answer at all
                ctx->state = STATE_ERROR;
                snprintf(ctx->status_msg, sizeof(ctx->status_msg),
                         "Receiver stopped responding. The transfer may be incomplete.");
            }
        }
    }
}
