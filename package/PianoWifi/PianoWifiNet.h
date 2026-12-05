/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoWifi's network boundary (level 8, docs/drivers/wifi.md section 13.7): the two interfaces through which frames and keys
 * cross between PianoWifi (the kext that owns the chip and its data path) and the rest of macOS. C, no other header than
 * <stdint.h>, so that user space includes the same file the kexts do.
 *
 *   1. In the kernel, PianoWifi <-> PianoWifiEthernet (en0): 802.3 frames both ways and the link's state. PianoWifiEthernet
 *      links against PianoWifi (a library dependency) and calls the three functions below.
 *   2. Kernel <-> user space, the 802.1X port: a kernel control socket (PF_SYSTEM / SYSPROTO_CONTROL, root only, one client at
 *      a time) over which the four-way handshake runs in user space. EAPOL frames come up on it (never on en0), EAPOL frames go
 *      down on it, and the keys the handshake derives are installed and the port opened (authorized) through it.
 *
 * What never crosses either: the network's name, the passphrase and the PMK (user space has them: it wrote the join profile);
 * the kext logs lengths and states only, never an address, a frame's bytes or a key.
 *
 * All multi-byte fields are little-endian (the tablet's own order). Every structure is packed and has a fixed size; a message
 * is the header and then exactly the structure its type names (EAPOL messages: the header, a small fixed part, the PDU).
 */
#ifndef PIANO_WIFI_NET_H
#define PIANO_WIFI_NET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================ 1. PianoWifi <-> PianoWifiEthernet (in the kernel)
 * Frames are Ethernet II as en0 carries them: destination, source, type, payload; 14 to PIANO_WIFI_NET_FRAME_MAX bytes, no
 * FCS. The station's frames must carry the station's own address as their source (the firmware drops others): en0 takes the
 * address PianoWifi publishes as the registry property piano-wifi-mac, and the link callback passes it again.
 *
 * Received frames: every frame of the associated access point except EAPOL (type 0x888e, which goes to the 802.1X port) is
 * given to `input`, on PianoWifi's own thread, only while the link is up. The frame lives only during the call (copy it).
 * Sent frames: piano_wifi_net_send copies the frame into PianoWifi's queue and returns at once; the queue is drained by
 * PianoWifi's thread. Only while the link is up (after the authorization): ENETDOWN otherwise.
 * The link: `link(ctx, 1, mac)` when the port is authorized (open networks: right after the association; WPA2: when the
 * 802.1X client sends PIANO_WIFI_8021X_AUTHORIZE), `link(ctx, 0, mac)` when the association ends.
 * The completions: `sent(ctx, 1)` on PianoWifi's thread at most once per transmit turn that freed at least one slot of the
 * TX ring (never once per frame), so the client's output (PianoWifiEthernet's pull model, piano-wifi-tx-pull) can go on.
 * `sent` may be null. `ifindex` returns the BSD interface's index for a scoped route lookup, or zero before registration. */
#define PIANO_WIFI_NET_VERSION 3u
#define PIANO_WIFI_NET_FRAME_MAX 1600u

struct piano_wifi_net_client {
  uint32_t version;                                                   /* PIANO_WIFI_NET_VERSION */
  void *ctx;                                                          /* given back to every callback */
  void (*input)(void *ctx, const uint8_t *frame, uint32_t length);   /* a received frame */
  void (*link)(void *ctx, int up, const uint8_t *mac);               /* the link's state and the station's address (6 bytes) */
  void (*sent)(void *ctx, int drained);                              /* optional: TX ring slots were freed (see above) */
  uint32_t (*ifindex)(void *ctx);                                    /* optional: the BSD interface index */
};

/* 0, or EBUSY (a client is attached already), EINVAL (a field missing, another version). The client is called as soon as
 * this returns (the link callback first, with the state at that moment). */
int piano_wifi_net_attach(const struct piano_wifi_net_client *client);
/* Optional receive path. `input` replaces the immediate callback for one radio poll.
 * `finish` closes that poll and reports the signal, or retracts quality when disabled.
 * Callbacks follow the same lifetime and serialization as the client's link callback. */
struct piano_wifi_net_rx_batch {
  void (*input)(void *ctx, const uint8_t *frame, uint32_t length);
  void (*finish)(void *ctx, int enabled, int rssi_dbm);
};
int piano_wifi_net_attach_rx_batch(const struct piano_wifi_net_client *client,
                                  const struct piano_wifi_net_rx_batch *rx);
/* Returns when no callback of the client runs and none will start. Never call it from inside a callback. */
void piano_wifi_net_detach(void *ctx);
/* 0 queued, ENETDOWN (no link), ENOBUFS (the queue is full: the frame is dropped), EMSGSIZE (shorter than 14 bytes or longer
 * than PIANO_WIFI_NET_FRAME_MAX). Any thread, never blocks for long (a short lock). */
int piano_wifi_net_send(const uint8_t *frame, uint32_t length);
/* How many slots of the TX ring are free this instant: 0 when the ring is full, the link is down, or no client is attached
 * (the states in which piano_wifi_net_send would refuse). en0's legacy pull loop checks this before each dequeue. */
uint32_t piano_wifi_net_tx_room(void);
/* Reserve before one dequeue. Zero stops the pull. A nonzero ticket must be used for the send or cancelled. */
uint64_t piano_wifi_net_tx_reserve(void);
void piano_wifi_net_tx_cancel(uint64_t ticket);
int piano_wifi_net_send_reserved(const uint8_t *frame, uint32_t length, uint64_t ticket);

/* ============================================================================== 2. the 802.1X port (kernel <-> user space)
 * The socket:  int s = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
 *              struct ctl_info info = {0}; strlcpy(info.ctl_name, PIANO_WIFI_8021X_CONTROL, sizeof info.ctl_name);
 *              ioctl(s, CTLIOCGINFO, &info);
 *              struct sockaddr_ctl sc = {sizeof sc, AF_SYSTEM, AF_SYS_CONTROL, info.ctl_id, 0};
 *              connect(s, (struct sockaddr *)&sc, sizeof sc);
 * Root only (the control is privileged). One client at a time: a second connect fails with EBUSY. The control exists only
 * with piano-wifi=8 (or higher); while level 8 has not reached the join the socket connects and simply hears nothing yet.
 * Each send() is one message and each recv() returns one message (datagrams; give recv a buffer of PIANO_WIFI_8021X_MSG_MAX).
 *
 * The exchange for WPA2-PSK (the four-way handshake and the group key, IEEE 802.11 section 12.7):
 *   kext -> client  LINK          on connect, and again at every change: state ASSOCIATED, the generation, both addresses,
 *                                 both RSN elements (what the handshake's MIC and its checks need)
 *   kext -> client  EAPOL_RX      message 1 (and 3) of the handshake from the access point
 *   client -> kext  EAPOL_TX      message 2 (and 4): the kext adds the Ethernet header (to the access point, from the station)
 *   client -> kext  KEY           the pairwise key (TK) once message 3 checked out; then the group key (GTK, its index and RSC)
 *   kext -> client  RESULT        for each KEY: the firmware's completion (status 0 is success)
 *   client -> kext  AUTHORIZE     the port opens: data frames flow and en0's link comes up
 *   kext -> client  LINK          state AUTHORIZED
 * Open networks need none of it: the kext authorizes by itself and the client only sees LINK messages.
 * Every request names the generation of the LINK message it answers; a request of an older association is refused (ESTALE),
 * so a slow client can never install a key into the next association.
 * WPA3-SAE: the exchange's authentication frames drive the join's authentication step, before the association's frames
 * exist — so on a WPA3-SAE join the LINK message (state ASSOCIATED, the association's addresses and generation) goes out
 * when the exchange is armed, before the commit is waited for, and AUTH_TX/AUTH_RX carry the exchange until the four-way
 * takes over. The association's own turn later keeps that same generation.
 *
 * Order rules the firmware imposes (the kext enforces them): the pairwise key before the group key (a group key that comes
 * first is held and installed right after the pairwise key's completion); EAPOL_TX only while the state is ASSOCIATED or
 * AUTHORIZED; KEY and AUTHORIZE only while ASSOCIATED or AUTHORIZED. */
#define PIANO_WIFI_8021X_CONTROL "com.unixnu.driver.PianoWifi.8021x"
#define PIANO_WIFI_8021X_VERSION 1u
#define PIANO_WIFI_8021X_MSG_MAX 2048u
#define PIANO_WIFI_8021X_EAPOL_MAX 1500u   /* an EAPOL PDU, from its version byte on */
#define PIANO_WIFI_POST_JOIN_DISCONNECT_GRACE_MS 500u

struct piano_wifi_8021x_hdr {
  uint16_t type;     /* PIANO_WIFI_8021X_* below */
  uint16_t length;   /* the whole message, this header included */
  uint32_t seq;      /* client -> kext: the client's own number, given back in the RESULT; kext -> client: a counter */
} __attribute__((packed));

enum {
  /* kext -> client */
  PIANO_WIFI_8021X_LINK = 1,        /* struct piano_wifi_8021x_link */
  PIANO_WIFI_8021X_EAPOL_RX = 2,    /* struct piano_wifi_8021x_eapol, then the PDU */
  PIANO_WIFI_8021X_RESULT = 3,      /* struct piano_wifi_8021x_result */
  PIANO_WIFI_8021X_PROFILE = 4,     /* struct piano_wifi_8021x_profile; ephemeral menu credential */
  PIANO_WIFI_8021X_AUTH_RX = 5,     /* struct piano_wifi_8021x_auth: an 802.11 authentication frame of the access point
                                       (WPA3-SAE, auth_alg 3), its body beyond the fixed fields in payload */
  /* client -> kext */
  PIANO_WIFI_8021X_EAPOL_TX = 16,   /* struct piano_wifi_8021x_eapol (src ignored), then the PDU */
  PIANO_WIFI_8021X_KEY = 17,        /* struct piano_wifi_8021x_key */
  PIANO_WIFI_8021X_AUTHORIZE = 18,  /* struct piano_wifi_8021x_request */
  PIANO_WIFI_8021X_LINK_QUERY = 19, /* struct piano_wifi_8021x_request (generation ignored): a LINK message comes back */
  PIANO_WIFI_8021X_LEAVE = 20,      /* struct piano_wifi_8021x_request: the client gives up (a wrong passphrase, say): the
                                       kext deauthenticates and the association ends (the LINK message says so) */
  PIANO_WIFI_8021X_AUTH_TX = 21     /* struct piano_wifi_8021x_auth: the authentication frame to send to the access point
                                       (WPA3-SAE commit and confirm, the client's SAE crypto's words) */
};

/* The SAE lane (WPA3-SAE Personal, AKM 00-0F-AC:8 with management frame protection required): the SAE commit and confirm
 * travel over 802.11 authentication frames whose fixed body (auth_alg 3, transaction sequence, status) the kext builds; the
 * variable part is the exchange's own: a commit carries the 2-byte little-endian finite cyclic group identifier (19, the
 * P-256 this suite runs), the sender's scalar (32 bytes, little endian) then its element (64: the x then the y of the curve
 * point), a confirm the send-confirm number (2, little endian) then the 32-byte confirm. The dragonfly crypto itself (the
 * passphrase never crosses this port, as the PMK never does) is the client's; the kext only relays and drives the frames.
 * AUTH_TX may carry the exchange's PMKID (16 bytes) once it is known, which the kext puts into the association request's
 * RSN element. Every field is checked against its bounds: a payload of any other length than its transaction's, or a PMKID
 * of any other length than 0 or 16, is refused (EINVAL), never trusted. */
#define PIANO_WIFI_8021X_AUTH_COMMIT_BYTES 98u   /* group id 2 + scalar 32 + element 64 */
#define PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES 34u  /* send-confirm 2 + confirm 32 */
#define PIANO_WIFI_8021X_AUTH_PAYLOAD_MAX PIANO_WIFI_8021X_AUTH_COMMIT_BYTES
#define PIANO_WIFI_8021X_AUTH_PMKID_BYTES 16u
#define PIANO_WIFI_8021X_AUTH_TX_COMMIT 1u
#define PIANO_WIFI_8021X_AUTH_TX_CONFIRM 2u
#define PIANO_WIFI_SAE_H2E_STATUS 126u  /* commit only */
#define PIANO_WIFI_RSNXE_ID 244u
#define PIANO_WIFI_RSNXE_H2E 0x20u
#define PIANO_WIFI_8021X_AUTH_TX_VERIFIED 3u  /* local verdict, no frame, status or payload */
#define PIANO_WIFI_8021X_AUTH_TX_MISMATCH 4u  /* local confirm MIC mismatch, no frame, status or payload */

struct piano_wifi_8021x_auth {
  uint32_t generation;
  uint16_t transaction;   /* 1 commit, 2 confirm, 3/4 local confirm verdicts */
  uint16_t payload_len;   /* commit: 98, confirm: 34, local verdicts: 0 */
  uint16_t status;        /* the frame's own status field (0 in the frames a station sends) */
  uint8_t pmkid_len;      /* AUTH_TX only: 0 or 16 */
  uint8_t reserved;
  uint8_t payload[PIANO_WIFI_8021X_AUTH_PAYLOAD_MAX];
  uint8_t pmkid[PIANO_WIFI_8021X_AUTH_PMKID_BYTES];
} __attribute__((packed));

/* A menu SET 20 has no root-only file for the supplicant to read.  The kext sends
 * this short-lived profile over the privileged control socket before LINK/EAPOL;
 * it is never logged or written to disk. */
struct piano_wifi_8021x_profile {
  uint32_t version;
  uint32_t generation;
  uint8_t security;                /* 0 open, 1 WPA2-PSK */
  uint8_t ssid_len;
  uint8_t psk_len;                 /* 0, 8..63 passphrase, or 64 hex PMK */
  uint8_t reserved;
  uint8_t ssid[32];
  uint8_t psk[64];
} __attribute__((packed));
static const uint32_t PIANO_WIFI_8021X_PROFILE_VERSION = 1u;

enum {
  PIANO_WIFI_8021X_STATE_IDLE = 0,        /* no association (yet, or any more) */
  PIANO_WIFI_8021X_STATE_ASSOCIATED = 1,  /* associated, the port closed: the handshake's turn */
  PIANO_WIFI_8021X_STATE_AUTHORIZED = 2   /* the port is open */
};

/* The BSD link is usable for DHCP only after the 802.1X port is authorized.
 * Keep this predicate beside the wire contract so the Ethernet personality and
 * host tests share the same gate. */
static inline int piano_wifi_net_link_is_up(uint32_t state)
{
  return state == PIANO_WIFI_8021X_STATE_AUTHORIZED;
}

static inline int piano_wifi_post_join_disconnect_grace(uint64_t now_ms, uint64_t authorized_ms)
{
  return authorized_ms != 0 && now_ms < authorized_ms + PIANO_WIFI_POST_JOIN_DISCONNECT_GRACE_MS;
}

/* What the client needs of the association. ap_rsn / own_rsn are whole elements (identifier 48, length, body) as the access
 * point's beacon or probe response carried its own and as the association request carried ours. For SAE H2E the
 * RSNE is followed by the complete RSNXE within each array. Open networks use zero bytes.
 * Ciphers and AKM are the 00-0F-AC suite types (4 CCMP-128, 2 TKIP; AKM 2 PSK, AKM 8 SAE). */
struct piano_wifi_8021x_link {
  uint32_t version;        /* PIANO_WIFI_8021X_VERSION */
  uint32_t state;          /* PIANO_WIFI_8021X_STATE_* */
  uint32_t generation;     /* one more for each association; requests must carry it */
  uint8_t own[6];          /* the station's address (the supplicant's SPA) */
  uint8_t bssid[6];        /* the access point's (the authenticator's AA) */
  uint16_t aid;
  uint16_t freq;           /* MHz */
  uint8_t security;        /* 0 open, 1 WPA2-PSK, 2 WPA3-SAE (the join profile's) */
  uint8_t pairwise;        /* the pairwise cipher's suite type */
  uint8_t group;           /* the group cipher's suite type */
  uint8_t akm;             /* the key management suite type */
  uint8_t ap_rsn_len;      /* bytes used in ap_rsn */
  uint8_t own_rsn_len;     /* bytes used in own_rsn */
  uint16_t reason;         /* state IDLE after an association: why it ended (the 802.11 reason, or 0 for the firmware's own) */
  uint8_t ap_rsn[64];
  uint8_t own_rsn[64];
} __attribute__((packed));

/* EAPOL_RX: the access point's address and the PDU's length, then the PDU (802.1X header first: version, type, body length).
 * EAPOL_TX: the same, the address ignored (the frame always goes to the associated access point). */
struct piano_wifi_8021x_eapol {
  uint32_t generation;
  uint8_t peer[6];
  uint16_t pdu_len;
} __attribute__((packed));

/* KEY: one key. Pairwise (`group` 0): index 0, the TK of the PTK (16 bytes for CCMP-128). Group (`group` 1): the GTK's index
 * (1-3) from the KDE, its bytes (16 for CCMP-128; 32 for TKIP: exactly as the GTK KDE carries them, the key, then the
 * authenticator's transmit Michael key, then its receive one; the kext puts them in the station's order for the firmware),
 * and its receive sequence counter (the RSC of message 3, the low 6 bytes used). On a WPA3-SAE association (AKM 8, PMF) the
 * group key may also be the IGTK: cipher 7 (BIP-CMAC-128), key id 4 or 5, 16 bytes, the KDE's IPN as its RSC. The kext copies
 * the bytes into the firmware's command and wipes every copy of its own as soon as the command is sent. */
struct piano_wifi_8021x_key {
  uint32_t generation;
  uint8_t group;           /* 0 pairwise, 1 group */
  uint8_t index;
  uint8_t cipher;          /* the suite type: 4 CCMP-128 (pairwise and group), 2 TKIP (group only) */
  uint8_t key_len;         /* bytes used in key */
  uint64_t rsc;
  uint8_t key[32];
} __attribute__((packed));

struct piano_wifi_8021x_request {
  uint32_t generation;
  uint16_t reason;         /* LEAVE: the 802.11 reason the deauthentication carries (e.g. 15, the handshake timed out) */
  uint16_t reserved;
} __attribute__((packed));

/* RESULT: the answer to the request whose seq it carries. status 0 done, or an errno: ESTALE (another generation), ENOTCONN
 * (no association), EINVAL (a field out of range), EBUSY (a request of the same kind is still running), EIO (the firmware
 * refused: detail is its status), ETIMEDOUT (the firmware did not answer within 2 s). */
struct piano_wifi_8021x_result {
  uint16_t request;        /* the request's type */
  int16_t status;
  uint32_t detail;
  uint32_t generation;
} __attribute__((packed));

#ifdef __cplusplus
}
#endif

#endif /* PIANO_WIFI_NET_H */
