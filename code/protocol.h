/*
 * File: protocol.h
 * Description: Contains all definitions, macros, protocol structures, 
 * and the global AppContext struct used to share state across modules.
 */

#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <net/if.h>
#include <linux/if_packet.h>

// --- PROTOCOL CONSTANTS ---
#define CUSTOM_ETHERTYPE 0x88B5     // Custom ethertype to bypass standard TCP/IP stack
#define OP_PING 0                   // Sender looking for receiver
#define OP_PONG 1                   // Receiver accepting connection
#define OP_DATA 2                   // Data fragment
#define OP_NACK 3                   // Missing fragments requested by receiver
#define OP_DONE 4                   // Transfer completed
#define OP_DONE_REQ 5               // Sender asking the receiver to re-confirm completion

#define BATCH_SIZE 256              // Number of packets sent/received in a single batch
#define MAX_JUMBO_PAYLOAD 8950      // Max payload size for 9000 MTU Jumbo Frames
#define MAX_DIR_ENTRIES 1024        // Maximum items shown in the File Browser
#define MIN_FRAME_LEN (14 + sizeof(struct file_meta)) // Smallest frame we can parse (headers + metadata)

// --- ENDIANNESS HELPERS (64-bit) ---
// Every multi-byte field on the wire is converted to network byte order so
// that hosts with different CPU endianness can interoperate. The standard
// library only provides 16/32-bit helpers, so 64-bit values need our own.
static inline uint64_t raw_bswap64(uint64_t v) {
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) r = (r << 8) | ((v >> (i * 8)) & 0xFF);
    return r;
}

static inline uint64_t raw_hton64(uint64_t v) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    return v;
#else
    return raw_bswap64(v);
#endif
}

static inline uint64_t raw_ntoh64(uint64_t v) {
    return raw_hton64(v); // Swapping is symmetric
}

// --- PROTOCOL STRUCTURES ---
// Note: __attribute__((packed)) prevents the compiler from adding empty bytes (padding).
// This ensures the struct maps exactly to the bytes sent over the network cable.

struct file_meta {
    uint8_t opcode;      
    uint32_t seq_num;    
    uint16_t data_size;  
    uint8_t is_eof;      
} __attribute__((packed));

struct handshake_info {
    uint64_t total_bytes;  
    uint16_t sender_mtu;   
    uint8_t is_dir;        
    char filename[256];    
} __attribute__((packed));

struct handshake_response {
    uint16_t negotiated_mtu;  
    uint32_t total_fragments; 
} __attribute__((packed));

struct custom_frame {
    unsigned char dest_mac[6];                 
    unsigned char src_mac[6];                  
    unsigned short ether_type;                 
    struct file_meta meta;                     
    unsigned char payload[MAX_JUMBO_PAYLOAD];  
} __attribute__((packed));

struct nack_payload {
    uint16_t count;          
    uint32_t sequences[349]; 
} __attribute__((packed));

// --- APPLICATION STATE MACHINE ---
typedef enum {
    STATE_SELECT_INTERFACE,
    STATE_IDLE,
    STATE_BROWSE_FILES,
    STATE_RECEIVER_WAITING_PING,
    STATE_RECEIVER_RECEIVING,
    STATE_RECEIVER_EXTRACTING, 
    STATE_SENDER_ARCHIVING,    
    STATE_SENDER_SENDING_PING,
    STATE_SENDER_WAITING_PONG,
    STATE_SENDER_TRANSFERRING,
    STATE_SENDER_WAITING_NACK, 
    STATE_DONE,
    STATE_ERROR
} AppState;

// --- FILE BROWSER STRUCTURE ---
typedef struct {
    char name[256];
    int is_dir;
} FileEntry;

// --- GLOBAL APPLICATION CONTEXT ---
// This struct prevents having functions with 20 parameters.
// It holds the entire state of the program.
typedef struct {
    int running;                     // 1 if app is running, 0 to exit
    AppState state;                  // Current state of the machine
    char status_msg[1024];            // Feedback message for the user

    // Network Interface Selection
    char interface_list[10][IFNAMSIZ];
    int interface_count;
    int current_selection;
    char active_interface[IFNAMSIZ];

    // File Browser State
    char current_dir[4096];
    FileEntry dir_entries[MAX_DIR_ENTRIES];
    int entry_count;
    int browser_sel;
    int scroll_offset;

    // Network State
    int sock_fd;
    unsigned char my_mac[6];
    unsigned char target_mac[6];
    struct sockaddr_ll sll;
    int local_mtu;
    int original_mtu;
    int negotiated_mtu;
    int neg_payload_size;

    // File Transfer State
    int file_fd;
    uint64_t total_bytes;
    uint64_t processed_bytes;
    uint32_t total_fragments;
    uint32_t sequence;
    uint8_t *bitmap;                 // Tracks which packets arrived (for NACK)
    uint8_t *file_map;               // Memory mapped file pointer

    // Control-frame reliability (prevents deadlocks when PONG/DONE frames are lost)
    long long last_control_ms;       // Sender: timestamp of last control frame activity
    int control_retries;             // Sender: consecutive control retransmissions
    long long last_data_ms;          // Receiver: timestamp of last DATA frame received
    uint32_t highest_seq;            // Receiver: highest fragment sequence received so far
    uint32_t first_missing;          // Receiver: every fragment below this one has arrived
    uint8_t sender_eof_seen;         // Receiver: 1 when the sender's EOF flag was received
    uint8_t receiver_mode;           // 1 when this host acts as receiver of the current transfer

    // Performance state
    long long last_nack_ms;          // Receiver: timestamp of the last NACK round (clock-based pacing)
    char net_warning[256];           // Non-fatal setup warnings shown in the dashboard

    // Diagnostics (printed at exit when RT_DEBUG_STATS is set)
    uint64_t dbg_dup_frames;         // Receiver: DATA frames that arrived twice
    uint64_t dbg_nack_requested;     // Receiver: total fragments requested via NACK
    uint64_t dbg_nack_rounds;        // Receiver: number of NACK rounds sent
    long long dbg_last_tick_ms;      // Receiver: timestamp of the previous tick
    long long dbg_max_tick_gap_ms;   // Receiver: worst gap between two ticks (stall detector)
    long long dbg_max_drain_ms;      // Receiver: worst time spent draining the socket
    long long dbg_max_nack_ms;       // Receiver: worst time spent building/sending NACKs
    long long dbg_draw_total_ms;     // UI: total time spent rendering
    long long dbg_draw_count;        // UI: number of rendered frames
    long long dbg_max_draw_ms;       // UI: worst single render

    char target_path[4354];          // Path of the file to send/receive
    char temp_tar_path[4354];        // Path of temporary archive (if directory)
    char original_filename[256];
    int is_dir_transfer;
} AppContext;

#endif // PROTOCOL_H
