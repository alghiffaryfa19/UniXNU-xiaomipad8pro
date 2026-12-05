// SPDX-License-Identifier: GPL-2.0-or-later
// piano-wifi-supplicant: the user-space side of PianoWifi's 802.1X port (docs/drivers/wifi.md section 13.7): the WPA2-Personal
// key handshake of a station joining the owner's own network, as IEEE 802.11-2020 section 12.7 describes it, over the kernel
// control socket com.unixnu.driver.PianoWifi.8021x (package/PianoWifi/PianoWifiNet.h is the whole contract).
//
//   piano-wifi-supplicant [--profile FILE] [--once]   run as root (a LaunchDaemon); FILE defaults to the root-only join profile
//   piano-wifi-supplicant --self-test                 the crypto against published vectors and a full exchange against a model
//
// What it does: reads the join profile (ssid=, security=wpa2-psk|wpa3-sae, psk= : a passphrase of 8-63 characters or 64
// hex digits) from a root:wheel mode-600 file in a mode-700 root directory, derives the PMK, connects to the port and waits.
// On LINK state 1 it answers message 1 of the four-way handshake with message 2, checks message 3 (replay counter, MIC, the
// access point's RSN element against the one the kext saw in its beacon), unwraps the group key, answers with message 4,
// hands the pairwise and the group key to the kext (KEY) and opens the port (AUTHORIZE). Group rekeys (group message 1) are
// answered with group message 2 and a new KEY. On a WPA3-SAE association (AKM 00-0F-AC:8, the LINK message's akm 8) the
// four-way runs with the SHA-256 suite -- PTK = KDF-384, MIC = HMAC-SHA256-128, key descriptor version 0 -- and message 3's
// IGTK KDE (00-0F-AC type 9) is handed over as a BIP-CMAC-128 key (cipher 7) with its IPN as the RSC. The SAE exchange
// itself (dragonfly, group 19, SaeCrypto.h) rides the kext's auth-frame relay (the review's second P1, wired both ways): on
// the association's LINK the commit goes out as AUTH_TX (the 98-byte group-19 payload: the 2-byte little-endian group
// identifier, the scalar, the element), the access point's commit comes back as AUTH_RX and is checked (the group, the
// curve, the reflection rule) before the keys derive, and the client's confirm answers it as AUTH_TX with the exchange's
// PMKID riding it; the peer's confirm arrives as AUTH_RX and is verified. The same association's later LINK refreshes the
// cached RSN elements (the association request's 40-byte element carries the PMKID: message 2 must send exactly those
// bytes). The verified exchange supplies its PMK to the four-way. A wrong MIC on message 3 after three tries, or no message 1 within 10 s, ends the association (LEAVE).
// Crypto: CommonCrypto (PBKDF2-HMAC-SHA1, HMAC-SHA1/SHA256, AES key wrap) and the self-contained P-256 of SaeP256.h, the
// system's own library and this repository's only new math.
//
// Logged (syslog, facility daemon, and stderr): states, message numbers, lengths and results only; never the network's name,
// a passphrase, a key, a nonce or an address.
#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sys_domain.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include "../../../package/PianoWifi/PianoWifiNet.h"
#include "../../../package/PianoWifi/WifiProfile.h"
#include "SaeCrypto.h"

#define DEFAULT_PROFILE PIANO_WIFI_PROFILE_PATH

static bool gSyslog;

static void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  char line[512];
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  fprintf(stderr, "piano-wifi-supplicant: %s\n", line);
  if (gSyslog) syslog(LOG_NOTICE, "%s", line);
}

static void wipe(void *p, size_t n)
{
  volatile uint8_t *v = p;
  while (n--) *v++ = 0;
}

// ---------------------------------------------------------------------------------------------------------- the crypto
// PRF-n of IEEE 802.11 12.7.1.2: HMAC-SHA1(K, A || 0 || B || i) for i = 0, 1, ... concatenated, the first `len` bytes.
static void prf_sha1(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len, uint8_t *out,
                     size_t len)
{
  size_t label_len = strlen(label), done = 0;
  uint8_t buf[256];
  for (uint8_t i = 0; done < len; i++) {
    size_t n = 0;
    memcpy(buf + n, label, label_len); n += label_len;
    buf[n++] = 0;
    memcpy(buf + n, data, data_len); n += data_len;
    buf[n++] = i;
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA1, key, key_len, buf, n, digest);
    size_t take = len - done < sizeof digest ? len - done : sizeof digest;
    memcpy(out + done, digest, take);
    done += take;
    wipe(digest, sizeof digest);
  }
  wipe(buf, sizeof buf);
}

static int pmk_from_passphrase(const char *passphrase, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
  return CCKeyDerivationPBKDF(kCCPBKDF2, passphrase, strlen(passphrase), ssid, ssid_len, kCCPRFHmacAlgSHA1, 4096, pmk, 32) ==
                 kCCSuccess ? 0 : -1;
}

// AES key unwrap (RFC 3394) with the KEK; 0 on success (the integrity check passed).
static int aes_unwrap(const uint8_t *kek, size_t kek_len, const uint8_t *wrapped, size_t wrapped_len, uint8_t *out,
                      size_t *out_len)
{
  if (wrapped_len < 24 || wrapped_len % 8) return -1;
  size_t n = CCSymmetricUnwrappedSize(kCCWRAPAES, wrapped_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, wrapped, wrapped_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

static int aes_wrap(const uint8_t *kek, size_t kek_len, const uint8_t *plain, size_t plain_len, uint8_t *out, size_t *out_len)
{
  size_t n = CCSymmetricWrappedSize(kCCWRAPAES, plain_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyWrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, plain, plain_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

// ------------------------------------------------------------------------------------------------ EAPOL-Key frames
// The 802.1X header (version, type 3 = Key, body length; 4 bytes) and the EAPOL-Key body of IEEE 802.11 12.7.2: descriptor
// type (2 = RSN), key information (big endian), key length, replay counter (8), nonce (32), IV (16), RSC (8), reserved (8),
// MIC (16 for the HMAC-SHA1 descriptor), key data length (2), key data.
enum { K_DESC = 4, K_INFO = 5, K_LEN = 7, K_REPLAY = 9, K_NONCE = 17, K_IV = 49, K_RSC = 65, K_MIC = 81, K_DATALEN = 97,
       K_DATA = 99 };
enum { KI_VERSION = 0x0007, KI_PAIRWISE = 0x0008, KI_INSTALL = 0x0040, KI_ACK = 0x0080, KI_MIC = 0x0100, KI_SECURE = 0x0200,
       KI_ERROR = 0x0400, KI_REQUEST = 0x0800, KI_ENCRYPTED = 0x1000 };

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

// RFC 4493 CMAC with CommonCrypto AES block encryption.
static bool encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
  size_t written = 0;
  return CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key, 16, NULL, in, 16, out, 16, &written) == kCCSuccess &&
         written == 16;
}

static void cmac_double(uint8_t block[16])
{
  const uint8_t reduction = (uint8_t)((block[0] >> 7) * 0x87u);
  for (size_t i = 0; i < 15; ++i)
    block[i] = (uint8_t)((block[i] << 1) | (block[i + 1] >> 7));
  block[15] = (uint8_t)((block[15] << 1) ^ reduction);
}

static bool aes_cmac(const uint8_t key[16], const uint8_t *data, size_t length, uint8_t mic[16])
{
  uint8_t subkey[16] = {0}, state[16] = {0}, block[16] = {0};
  bool ok = encrypt_block(key, state, subkey);
  if (ok) cmac_double(subkey);
  while (ok && length > 16) {
    for (size_t i = 0; i < 16; ++i) block[i] = state[i] ^ data[i];
    ok = encrypt_block(key, block, state);
    data += 16;
    length -= 16;
  }
  if (ok) {
    if (length < 16) cmac_double(subkey);
    for (size_t i = 0; i < 16; ++i) {
      const uint8_t byte = i < length ? data[i] : i == length ? 0x80 : 0;
      block[i] = state[i] ^ subkey[i] ^ byte;
    }
    ok = encrypt_block(key, block, mic);
  }
  wipe(subkey, sizeof subkey);
  wipe(state, sizeof state);
  wipe(block, sizeof block);
  return ok;
}

static bool mic_of(const uint8_t kck[16], const uint8_t *frame, size_t len, uint8_t mic[16], bool cmac)
{
  uint8_t copy[PIANO_WIFI_8021X_EAPOL_MAX];
  if (len > sizeof copy || len < K_DATA) return false;
  memcpy(copy, frame, len);
  memset(copy + K_MIC, 0, 16);
  bool ok = true;
  if (cmac) {
    ok = aes_cmac(kck, copy, len, mic);
  } else {
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA1, kck, 16, copy, len, digest);
    memcpy(mic, digest, 16);
    wipe(digest, sizeof digest);
  }
  return ok;
}

// An outgoing EAPOL-Key frame (version 2 of 802.1X); returns its length.
static uint8_t gEapolVersion = 2;   // the 802.1X version our frames carry: the access point's own (from its message 1)

static size_t build_key(uint8_t *f, uint8_t ver, uint16_t info, const uint8_t replay[8], const uint8_t *nonce,
                        const uint8_t *data, uint16_t data_len, const uint8_t kck[16], bool cmac)
{
  size_t len = K_DATA + data_len;
  memset(f, 0, len);
  f[0] = gEapolVersion; f[1] = 3; put_be16(f + 2, (uint16_t)(len - 4));
  f[K_DESC] = 2;
  put_be16(f + K_INFO, (uint16_t)((info & ~KI_VERSION) | ver));
  memcpy(f + K_REPLAY, replay, 8);
  if (nonce) memcpy(f + K_NONCE, nonce, 32);
  put_be16(f + K_DATALEN, data_len);
  if (data_len) memcpy(f + K_DATA, data, data_len);
  if ((info & KI_MIC) && !mic_of(kck, f, len, f + K_MIC, cmac)) return 0;
  return len;
}

// LINK carries an RSNE followed by an RSNXE on H2E associations.
static size_t rsne_length(const uint8_t *elements, size_t length)
{
  if (length < 2 || elements[0] != 48) return 0;
  const size_t rsne = 2u + elements[1];
  return rsne <= length ? rsne : 0;
}

static bool rsnxe_h2e(const uint8_t *elements, size_t length)
{
  const size_t at = rsne_length(elements, length);
  return at && length - at >= 3 && elements[at] == PIANO_WIFI_RSNXE_ID &&
         2u + elements[at + 1] == length - at && (elements[at + 2] & 15u) + 1 == elements[at + 1] &&
         (elements[at + 2] & PIANO_WIFI_RSNXE_H2E);
}

// The KDEs of decrypted key data: the GTK (dd 00-0F-AC type 1, then key id/tx, reserved, the key) and, on a WPA3 access
// point, the IGTK (type 9: key id (2), IPN (6), the 16-byte BIP-CMAC-128 key); also checks that the RSN element in the key
// data matches the one the kext saw in the beacon. The IGTK outputs may be NULL (a WPA2 access point sends none).
static int parse_key_data(const uint8_t *d, size_t n, const uint8_t *ap_rsn, size_t ap_rsn_len, bool want_rsn, uint8_t gtk[32],
                          size_t *gtk_len, uint8_t *gtk_index, uint8_t igtk[16], uint8_t *igtk_len, uint8_t *igtk_id,
                          uint8_t *ipn)
{
  const bool h2e = rsnxe_h2e(ap_rsn, ap_rsn_len);
  const size_t rsne_len = h2e ? rsne_length(ap_rsn, ap_rsn_len) : ap_rsn_len;
  const size_t rsnxe_len = ap_rsn_len - rsne_len;
  bool rsn_ok = !want_rsn, rsnxe_ok = !rsnxe_len, have_gtk = false;
  for (size_t i = 0; i + 2 <= n;) {
    uint8_t id = d[i], len = d[i + 1];
    if (id == 0xdd && len == 0) break;                    // padding
    if (i + 2 + len > n) return -1;
    if (id == 48 && want_rsn) rsn_ok = (size_t)len + 2 == rsne_len && memcmp(d + i, ap_rsn, rsne_len) == 0;
    if (id == PIANO_WIFI_RSNXE_ID && rsnxe_len) {
      if (rsnxe_ok || (size_t)len + 2 != rsnxe_len || memcmp(d + i, ap_rsn + rsne_len, rsnxe_len) != 0) return -2;
      rsnxe_ok = true;
    }
    if (id == 0xdd && len >= 6 && d[i + 2] == 0x00 && d[i + 3] == 0x0f && d[i + 4] == 0xac) {
      if (d[i + 5] == 1) {
        size_t gl = (size_t)len - 6;
        if (gl < 16 || gl > 32) return -1;
        *gtk_index = d[i + 6] & 3;
        memcpy(gtk, d + i + 8, gl);
        *gtk_len = gl;
        have_gtk = true;
      } else if (d[i + 5] == 9 && igtk) {
        if (len != 28) return -1;                         // key id (2) + IPN (6) + the 16-byte BIP-CMAC-128 key
        uint16_t kid = (uint16_t)(d[i + 6] | (d[i + 7] << 8));   // the key id is little endian on the wire
        if (kid != 4 && kid != 5) return -1;              // PMF's group integrity keys are id 4 or 5, nothing else
        *igtk_id = (uint8_t)kid;
        if (ipn) memcpy(ipn, d + i + 8, 6);
        memcpy(igtk, d + i + 14, 16);
        *igtk_len = 16;
      }
    }
    i += 2 + (size_t)len;
  }
  if (!rsn_ok || !rsnxe_ok) return -2;
  return have_gtk ? 0 : -3;
}

// ------------------------------------------------------------------------------------------------------- the exchange
struct handshake {
  uint32_t generation;
  int state;                        // 0 waiting for message 1, 1 message 2 sent, 2 done (keys handed over)
  uint8_t aa[6], spa[6], anonce[32], snonce[32], replay[8];
  bool replay_seen;
  uint8_t akm;                      // the association's key management suite type (2 PSK, 8 SAE; 0 open)
  uint8_t key_ver;                  // the EAPOL-Key descriptor version this association uses (2 SHA-1, 0 AKM-defined
                                    // = AES-CMAC for AKM 8)
  uint8_t ptk[48];                  // KCK 16, KEK 16, TK 16 (CCMP-128)
  struct sae sae;                   // the SAE exchange of a WPA3 association (commit ready, then KCK/PMK)
  bool sae_commit, sae_verified, sae_h2e;
  uint8_t ap_rsn[64], own_rsn[64];
  size_t ap_rsn_len, own_rsn_len;
  uint8_t pairwise, group;
  int bad_mic;
  bool igtk_have;                   // the IGTK this association has installed (its id and bytes), so an authenticated
  uint8_t igtk_id;                  // retransmission cannot reinstall it and reset the BIP replay protection
  uint8_t igtk_key[16];
};

// Sends one message to the kext (header + body + optional tail); returns 0 or -errno.
typedef int (*send_fn)(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len);

static int send_eapol(send_fn send, void *ctx, const struct handshake *h, const uint8_t *frame, size_t len)
{
  struct piano_wifi_8021x_eapol e = { .generation = h->generation, .pdu_len = (uint16_t)len };
  return send(ctx, PIANO_WIFI_8021X_EAPOL_TX, &e, sizeof e, frame, len);
}

static int send_key(send_fn send, void *ctx, const struct handshake *h, int group, uint8_t index, uint8_t cipher,
                    const uint8_t *key, uint8_t key_len, uint64_t rsc)
{
  struct piano_wifi_8021x_key k = { .generation = h->generation, .group = (uint8_t)group, .index = index, .cipher = cipher,
                                    .key_len = key_len, .rsc = rsc };
  memcpy(k.key, key, key_len);
  int rc = send(ctx, PIANO_WIFI_8021X_KEY, &k, sizeof k, NULL, 0);
  wipe(&k, sizeof k);
  return rc;
}

static int send_request(send_fn send, void *ctx, uint16_t type, uint32_t generation, uint16_t reason)
{
  struct piano_wifi_8021x_request r = { .generation = generation, .reason = reason };
  return send(ctx, type, &r, sizeof r, NULL, 0);
}

static bool uses_pmf_akm(uint8_t akm)
{
  return akm == 6 || akm == 8;
}

static uint8_t descriptor_version(uint8_t akm)
{
  if (akm == 8) return 0;   // AKM-defined AES-CMAC
  return akm == 6 ? 3 : 2;
}

static void derive_ptk(const uint8_t pmk[32], struct handshake *h)
{
  uint8_t data[76];
  bool aa_first = memcmp(h->aa, h->spa, 6) < 0;
  memcpy(data, aa_first ? h->aa : h->spa, 6);
  memcpy(data + 6, aa_first ? h->spa : h->aa, 6);
  bool an_first = memcmp(h->anonce, h->snonce, 32) < 0;
  memcpy(data + 12, an_first ? h->anonce : h->snonce, 32);
  memcpy(data + 44, an_first ? h->snonce : h->anonce, 32);
  if (uses_pmf_akm(h->akm)) sae_kdf256(pmk, 32, "Pairwise key expansion", data, sizeof data, h->ptk, 48);   // KDF-384 (SHA-256)
  else prf_sha1(pmk, 32, "Pairwise key expansion", data, sizeof data, h->ptk, 48);
  wipe(data, sizeof data);
}

static uint64_t le64_of(const uint8_t *p)
{
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
  return v;
}

static uint64_t le64n_of(const uint8_t *p, size_t n)   // a short little-endian field (the IGTK KDE's IPN)
{
  uint64_t v = 0;
  for (size_t i = n; i > 0; i--) v = v << 8 | p[i - 1];
  return v;
}

// Hands the IGTK (a BIP-CMAC-128 key, cipher 7, its IPN as the RSC) to the kext -- unless the exact same key id and
// key bytes are already installed: a retransmitted message 3 or group message 1 carries a higher EAPOL replay
// counter but the same key, and reinstalling it would reset the kext's IPN state and reopen BIP replay. 0 on success.
static int install_igtk(send_fn send, void *ctx, struct handshake *h, uint8_t id, const uint8_t key[16],
                        const uint8_t ipn[6])
{
  if (h->igtk_have && h->igtk_id == id && memcmp(h->igtk_key, key, 16) == 0) {
    say("the integrity group key (id %u) is the one already installed: not reinstalling it", id);
    return 0;
  }
  int rc = send_key(send, ctx, h, 1, id, 7, key, 16, le64n_of(ipn, 6));
  if (rc == 0) {
    memcpy(h->igtk_key, key, 16);
    h->igtk_id = id;
    h->igtk_have = true;
  }
  return rc;
}

// --------------------------------------------------------------------------- the wifi-sae relay (AUTH_TX / AUTH_RX)
#define SAE_GROUP 19

// The commit's 98-byte payload as the wire wants it (PianoWifiNet.h's boundary): the finite cyclic group's identifier
// (little endian 19, the P-256 this suite runs), then the scalar, then the element.
static void sae_commit_payload(const struct sae *s, uint8_t out[PIANO_WIFI_8021X_AUTH_COMMIT_BYTES])
{
  out[0] = (uint8_t)SAE_GROUP;
  out[1] = 0;
  memcpy(out + 2, s->own_scalar, SAE_SCALAR_LEN);
  memcpy(out + 2 + SAE_SCALAR_LEN, s->own_element, SAE_ELEMENT_LEN);
}

static int send_auth(send_fn send, void *ctx, const struct handshake *h, uint16_t transaction,
                     const uint8_t *payload, uint16_t payload_len, const uint8_t pmkid[16])
{
  struct piano_wifi_8021x_auth a = { .generation = h->generation, .transaction = transaction, .payload_len = payload_len,
                                     .pmkid_len = (uint8_t)(pmkid ? PIANO_WIFI_8021X_AUTH_PMKID_BYTES : 0) };
  if (transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT && h->sae_h2e) a.status = PIANO_WIFI_SAE_H2E_STATUS;
  if (payload_len) memcpy(a.payload, payload, payload_len);
  if (pmkid) memcpy(a.pmkid, pmkid, PIANO_WIFI_8021X_AUTH_PMKID_BYTES);
  int rc = send(ctx, PIANO_WIFI_8021X_AUTH_TX, &a, sizeof a, NULL, 0);
  wipe(&a, sizeof a);
  return rc;
}

// The client's commit, as AUTH_TX: the dragonfly commit prepared at the association's LINK goes out (the kext drives the
// frame and waits for the access point's answer). 0 sent.
static int sae_send_commit(send_fn send, void *ctx, struct handshake *h)
{
  if (!h->sae_commit) return -EINVAL;
  uint8_t payload[PIANO_WIFI_8021X_AUTH_COMMIT_BYTES];
  sae_commit_payload(&h->sae, payload);
  int rc = send_auth(send, ctx, h, PIANO_WIFI_8021X_AUTH_TX_COMMIT, payload, (uint16_t)sizeof payload, NULL);
  wipe(payload, sizeof payload);
  return rc;
}

// One authentication frame of the access point's (AUTH_RX, every field bounds-checked by the kext): the peer's commit
// checked (the group this suite runs, the scalar in range, the element on the curve, never a reflection of our own) and
// processed — the client's confirm answers it as AUTH_TX, the exchange's PMKID riding it for the association request's
// RSN element; the peer's confirm is verified with a constant-time compare. 0 ok, <0 to leave.
static int on_auth_rx(struct handshake *h, const struct piano_wifi_8021x_auth *a, send_fn send, void *ctx)
{
  if (!h->sae_commit || a->generation != h->generation) return 0;   // only frames from this association's SAE exchange
  const uint16_t expected = h->sae_h2e && a->transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT ? PIANO_WIFI_SAE_H2E_STATUS : 0;
  if (a->status != expected) return -1;
  if (a->transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT) {
    if (a->payload_len != PIANO_WIFI_8021X_AUTH_COMMIT_BYTES) return -1;
    const uint16_t group = (uint16_t)(a->payload[0] | a->payload[1] << 8);
    if (group != SAE_GROUP) { say("the access point's commit names group %u, not 19: refused", group); return -1; }
    int rc = sae_commit_check(&h->sae, a->payload + 2, a->payload + 2 + SAE_SCALAR_LEN);
    if (rc == -2) return 0;               // a reflection of our own commit: silently discarded
    if (rc != 0) { say("the access point's commit is not a P-256 commit: refused"); return -1; }
    if (sae_process_commit(&h->sae) != 0) { say("the SAE keys could not be derived: refused"); return -1; }
    uint8_t payload[PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES];
    if (sae_write_confirm(&h->sae, payload) != 0) return -1;
    int rc2 = send_auth(send, ctx, h, PIANO_WIFI_8021X_AUTH_TX_CONFIRM, payload, (uint16_t)sizeof payload, h->sae.pmkid);
    wipe(payload, sizeof payload);
    say("the access point's commit taken: the client's confirm sent (%d)", rc2);
    return rc2 == 0 ? 0 : -1;
  }
  if (a->transaction == PIANO_WIFI_8021X_AUTH_TX_CONFIRM) {
    if (a->payload_len != PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES || h->sae.state < 2) return -1;
    if (h->sae_verified) return 0;
    const bool verified = sae_check_confirm(&h->sae, a->payload) == 0;
    const uint16_t verdict = verified ? PIANO_WIFI_8021X_AUTH_TX_VERIFIED : PIANO_WIFI_8021X_AUTH_TX_MISMATCH;
    const int rc = send_auth(send, ctx, h, verdict, NULL, 0, NULL);
    h->sae_verified = verified && rc == 0;
    if (!verified) say("SAE peer confirm MIC mismatch");
    return h->sae_verified ? 0 : -1;
  }
  return 0;
}

// One received EAPOL frame; returns 1 when the keys went to the kext (the caller then authorizes), 0 otherwise, <0 to leave.
static int on_eapol(const uint8_t pmk[32], struct handshake *h, const uint8_t *f, size_t len, send_fn send, void *ctx)
{
  const bool cmac = uses_pmf_akm(h->akm);
  if (h->akm == 8) {
    if (!h->sae_verified) return 0;
    pmk = h->sae.pmk;
  }
  if (!pmk) return 0;
  if (len < K_DATA || f[1] != 3 || f[K_DESC] != 2) { say("an EAPOL frame of %zu bytes that is not an RSN key frame: ignored", len); return 0; }
  uint16_t info = be16(f + K_INFO), data_len = be16(f + K_DATALEN);
  if ((size_t)K_DATA + data_len > len || (info & KI_VERSION) != h->key_ver) { say("a key frame of %zu bytes with key data %u or descriptor version %u: ignored", len, data_len, info & KI_VERSION); return 0; }
  if (h->replay_seen && memcmp(f + K_REPLAY, h->replay, 8) <= 0 && (info & KI_MIC)) { say("a key frame with an old replay counter: ignored"); return 0; }
  uint8_t *kck = h->ptk, *kek = h->ptk + 16, *tk = h->ptk + 32;
  uint8_t out[PIANO_WIFI_8021X_EAPOL_MAX];
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && !(info & KI_MIC)) {                       // message 1
    gEapolVersion = (f[0] == 1 || f[0] == 2) ? f[0] : 2;
    memcpy(h->anonce, f + K_NONCE, 32);
    memcpy(h->replay, f + K_REPLAY, 8);
    h->replay_seen = true;
    arc4random_buf(h->snonce, 32);
    derive_ptk(pmk, h);
    size_t n = build_key(out, h->key_ver, 2 | KI_PAIRWISE | KI_MIC, h->replay, h->snonce, h->own_rsn, (uint16_t)h->own_rsn_len, kck, cmac);
    if (!n) return -1;
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 1 (%zu bytes) answered with message 2 (%zu bytes): %d", len, n, rc);
    h->state = 1;
    return 0;
  }
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC) && (info & KI_INSTALL)) {  // message 3
    if (h->state < 1) { say("four-way message 3 before message 1: ignored"); return 0; }
    uint8_t mic[16];
    if (!mic_of(kck, f, len, mic, cmac)) return -1;
    if (memcmp(mic, f + K_MIC, 16) != 0) {
      say("four-way message 3: the MIC does not match (a wrong passphrase?): ignored");
      return ++h->bad_mic >= 3 ? -1 : 0;
    }
    memcpy(h->replay, f + K_REPLAY, 8);
    uint8_t plain[256], gtk[32], gtk_index = 0, igtk[16], igtk_id = 0, igtk_len = 0, ipn[6] = { 0 };
    size_t plain_len = sizeof plain, gtk_len = 0;
    if (!(info & KI_ENCRYPTED) || aes_unwrap(kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0) {
      say("four-way message 3: its key data does not unwrap");
      return -1;
    }
    int pr = parse_key_data(plain, plain_len, h->ap_rsn, h->ap_rsn_len, true, gtk, &gtk_len, &gtk_index,
                            igtk, &igtk_len, &igtk_id, ipn);
    wipe(plain, sizeof plain);
    if (pr == -2) { say("four-way message 3: its RSN elements differ from the beacon: leaving"); return -1; }
    if (pr != 0) { say("four-way message 3: no usable group key in its key data (%d)", pr); return -1; }
    if (uses_pmf_akm(h->akm) && !igtk_len) {          // PMF fail closed: an SAE association's message 3 carries the IGTK
      say("four-way message 3: no integrity group key for the PMF association: leaving");
      return -1;
    }
    size_t n = build_key(out, h->key_ver, 2 | KI_PAIRWISE | KI_MIC | KI_SECURE, h->replay, NULL, NULL, 0, kck, cmac);
    if (!n) return -1;
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 3 (%zu bytes) checked, answered with message 4 (%zu bytes): %d", len, n, rc);
    int r1 = send_key(send, ctx, h, 0, 0, h->pairwise ? h->pairwise : 4, tk, 16, 0);
    int r2 = send_key(send, ctx, h, 1, gtk_index, h->group ? h->group : 4, gtk, (uint8_t)gtk_len, le64_of(f + K_RSC));
    wipe(gtk, sizeof gtk);
    int r3 = 0;
    if (igtk_len) {                                            // the IGTK: a BIP-CMAC-128 key (cipher 7), IPN as its RSC
      r3 = install_igtk(send, ctx, h, igtk_id, igtk, ipn);
      wipe(igtk, sizeof igtk);
    }
    say("keys handed over: pairwise %d, group (index %u, %zu bytes) %d%s%d", r1, gtk_index, gtk_len, r2,
        igtk_len ? ", integrity group key (cipher 7) " : "", r3);
    h->state = 2;
    return (r1 == 0 && r2 == 0 && r3 == 0) ? 1 : -1;   // a failed IGTK install must not open the link
  }
  if (!(info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC)) {                      // group message 1 (a rekey)
    uint8_t mic[16];
    if (!mic_of(kck, f, len, mic, cmac)) return -1;
    if (h->state < 2 || memcmp(mic, f + K_MIC, 16) != 0) { say("group message 1: not after the four-way or a wrong MIC: ignored"); return 0; }
    memcpy(h->replay, f + K_REPLAY, 8);
    uint8_t plain[256], gtk[32], gtk_index = 0, igtk[16], igtk_id = 0, igtk_len = 0, ipn[6] = { 0 };
    size_t plain_len = sizeof plain, gtk_len = 0;
    if (aes_unwrap(kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0 ||
        parse_key_data(plain, plain_len, NULL, 0, false, gtk, &gtk_len, &gtk_index, igtk, &igtk_len, &igtk_id, ipn) != 0) {
      wipe(plain, sizeof plain);
      say("group message 1: its key data does not unwrap or carries no group key: ignored");
      return 0;
    }
    wipe(plain, sizeof plain);
    if (uses_pmf_akm(h->akm) && !igtk_len) {          // PMF fail closed: a PMF association's rekey carries the IGTK too
      say("group message 1: no integrity group key for the PMF association: leaving");
      return -1;
    }
    size_t n = build_key(out, h->key_ver, 2 | KI_MIC | KI_SECURE, h->replay, NULL, NULL, 0, kck, cmac);
    if (!n) return -1;
    int rc = send_eapol(send, ctx, h, out, n);
    int r2 = send_key(send, ctx, h, 1, gtk_index, h->group ? h->group : 4, gtk, (uint8_t)gtk_len, le64_of(f + K_RSC));
    wipe(gtk, sizeof gtk);
    int r3 = 0;
    if (igtk_len) {
      r3 = install_igtk(send, ctx, h, igtk_id, igtk, ipn);
      wipe(igtk, sizeof igtk);
    }
    say("group rekey (index %u): message 2 %d, key %d%s%d", gtk_index, rc, r2, igtk_len ? ", integrity key " : "", r3);
    return (r2 == 0 && r3 == 0) ? 0 : -1;
  }
  say("a key frame (information 0x%04x, %zu bytes) this side does not expect: ignored", info, len);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------- the profile
struct profile {
  uint8_t ssid[32];
  size_t ssid_len;
  char psk[65];
  bool wpa2;
  bool sae;                          // security=wpa3-sae: the psk field holds an SAE password
};

static const char *parse_profile(const uint8_t *text, uint32_t length, struct profile *p)
{
  struct piano_wifi_profile parsed;
  const char *problem = piano_wifi_profile_parse(text, length, &parsed);
  if (!problem && parsed.security == PianoWifiSecOpen) problem = "not a personal security profile";
  if (!problem) {
    *p = (struct profile){.ssid_len = parsed.ssid_len, .wpa2 = parsed.security == PianoWifiSecWpa2Psk, .sae = parsed.security == PianoWifiSecSae};
    memcpy(p->ssid, parsed.ssid, parsed.ssid_len);
    memcpy(p->psk, parsed.psk, parsed.psk_len);
  }
  piano_wifi_profile_wipe(&parsed);
  return problem;
}

static int read_profile(const char *path, struct profile *p)
{
  memset(p, 0, sizeof *p);
  char dir[1024];
  int length = snprintf(dir, sizeof dir, "%s", path);
  if (length < 0 || (size_t)length >= sizeof dir) return -1;
  char *slash = strrchr(dir, '/');
  if (!slash) return -1;
  *slash = 0;
  struct stat sd, sf;
  if (lstat(dir, &sd) != 0) { say("no join profile yet (its directory is not there)"); return -1; }
  if (!S_ISDIR(sd.st_mode) || sd.st_uid != 0 || (sd.st_mode & 0077)) { say("the profile's directory is not root-only (mode 700): refused"); return -1; }
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0 || fstat(fd, &sf) != 0 || !S_ISREG(sf.st_mode) || sf.st_uid != 0 || (sf.st_mode & 0077) || sf.st_size > 4096) {
    if (fd >= 0) close(fd);
    say("the profile is missing or not a root-only file (mode 600, at most 4 KiB): refused");
    return -1;
  }
  uint8_t buf[4097];
  size_t got = 0;
  ssize_t n;
  do {
    n = read(fd, buf + got, sizeof buf - got);
    if (n > 0) got += (size_t)n;
  } while (got < sizeof buf && (n > 0 || (n < 0 && errno == EINTR)));
  close(fd);
  const char *problem = n < 0 || got == sizeof buf || got != (size_t)sf.st_size ?
                        "incomplete or oversized profile" : parse_profile(buf, (uint32_t)got, p);
  wipe(buf, sizeof buf);
  if (problem) { say("the profile was refused: %s", problem); return -1; }
  say("profile read: a network name of %zu byte(s), %s, a passphrase of %zu character(s)",
      p->ssid_len, p->sae ? "WPA3-SAE" : "WPA2-PSK", strlen(p->psk));
  return 0;
}

static int pmk_of_profile(const struct profile *p, uint8_t pmk[32])
{
  size_t pl = strnlen(p->psk, sizeof p->psk);
  if (pl == 64) {                                   // a raw PSK in hex
    for (size_t i = 0; i < pl; ++i)
      if (piano_wifi_profile_hex((uint8_t)p->psk[i]) < 0) return -1;
    for (size_t i = 0; i < 32; ++i)
      pmk[i] = (uint8_t)(piano_wifi_profile_hex((uint8_t)p->psk[2 * i]) << 4 |
                        piano_wifi_profile_hex((uint8_t)p->psk[2 * i + 1]));
    return 0;
  }
  if (pl < 8 || pl > 63) return -1;
  for (size_t i = 0; i < pl; ++i)
    if ((uint8_t)p->psk[i] < 0x20 || (uint8_t)p->psk[i] > 0x7e) return -1;
  return pmk_from_passphrase(p->psk, p->ssid, p->ssid_len, pmk);
}

// The PMK of the profile file as it is now: read again only when the file changed (its inode, size or time), so a profile placed
// or replaced while the daemon runs is taken at the next association, and the daemon never has to exit for want of one (an exit
// left launchd's 10 s respawn throttle between the daemon and the port: the access point's message 1 came and went unanswered).
// A wpa3-sae profile keeps its passphrase here instead: its PMK comes out of the SAE exchange at the association, not from
// the passphrase alone. A stored 64-hex raw PMK is a WPA2 credential.
struct pmk_state {
  bool have;
  uint8_t pmk[32];
  bool sae;
  char sae_psk[65];
  uint8_t sae_ssid[32];
  size_t sae_ssid_len;
  bool got;                                   // the current file version was processed (a PMK, or an SAE passphrase)
  ino_t ino;
  off_t size;
  struct timespec mtime;
};

static bool set_pmk_profile(const struct profile *prof, struct pmk_state *ps);

static bool load_pmk(const char *path, struct pmk_state *ps)
{
  struct stat st;
  bool stamped = lstat(path, &st) == 0;
  if (stamped && ps->got && st.st_ino == ps->ino && st.st_size == ps->size && st.st_mtimespec.tv_sec == ps->mtime.tv_sec &&
      st.st_mtimespec.tv_nsec == ps->mtime.tv_nsec)
    return true;
  wipe(ps->pmk, sizeof ps->pmk);
  wipe(ps->sae_psk, sizeof ps->sae_psk);
  wipe(ps->sae_ssid, sizeof ps->sae_ssid);
  ps->sae_ssid_len = 0;
  ps->have = false;
  ps->sae = false;
  ps->got = false;
  struct profile prof;
  if (!stamped || read_profile(path, &prof) != 0) return false;
  bool ok = set_pmk_profile(&prof, ps);
  wipe(&prof, sizeof prof);
  if (!ok) { say("the profile's key could not be derived"); wipe(ps->pmk, sizeof ps->pmk); ps->sae = false; return false; }
  ps->got = true;
  ps->ino = st.st_ino;
  ps->size = st.st_size;
  ps->mtime = st.st_mtimespec;
  return true;
}

// A menu association has no profile file.  The kext sends the validated
// credential over the privileged 802.1X socket; keep it in this process only,
// with the same length-only logging as the file path.
static bool profile_from_wire(const struct piano_wifi_8021x_profile *wire, struct profile *out)
{
  if (!wire || wire->version != PIANO_WIFI_8021X_PROFILE_VERSION || wire->ssid_len < 1 || wire->ssid_len > 32 ||
      wire->psk_len > 64 || wire->security > 2)
    return false;
  if (wire->security >= 1 && wire->psk_len != 64 && (wire->psk_len < 8 || wire->psk_len > 63)) return false;
  if (wire->security == 0 && wire->psk_len != 0) return false;
  if (wire->security == PianoWifiSecSae && piano_wifi_sae_password_problem(wire->psk, wire->psk_len)) return false;
  if (memchr(wire->psk, 0, wire->psk_len)) return false;
  memset(out, 0, sizeof *out);
  out->ssid_len = wire->ssid_len;
  memcpy(out->ssid, wire->ssid, out->ssid_len);
  out->wpa2 = wire->security == PianoWifiSecWpa2Psk;
  out->sae = wire->security == PianoWifiSecSae;
  if (wire->psk_len) memcpy(out->psk, wire->psk, wire->psk_len);
  out->psk[wire->psk_len] = 0;
  return true;
}

static bool set_pmk_profile(const struct profile *prof, struct pmk_state *ps)
{
  wipe(ps->pmk, sizeof ps->pmk);
  wipe(ps->sae_psk, sizeof ps->sae_psk);
  wipe(ps->sae_ssid, sizeof ps->sae_ssid);
  ps->sae_ssid_len = 0;
  ps->have = false;
  ps->sae = false;
  if (!prof) return false;
  if (prof->sae) {
    size_t length = strnlen(prof->psk, sizeof prof->psk);
    if (piano_wifi_sae_password_problem((const uint8_t *)prof->psk, (uint32_t)length)) return false;
    memcpy(ps->sae_psk, prof->psk, length + 1);
    memcpy(ps->sae_ssid, prof->ssid, prof->ssid_len);
    ps->sae_ssid_len = prof->ssid_len;
    ps->sae = true;
    ps->ino = 0;
    ps->size = 0;
    memset(&ps->mtime, 0, sizeof ps->mtime);
    return true;
  }
  if (!prof->wpa2 || pmk_of_profile(prof, ps->pmk) != 0) return false;
  ps->have = true;
  ps->ino = 0;
  ps->size = 0;
  memset(&ps->mtime, 0, sizeof ps->mtime);
  return true;
}

// --------------------------------------------------------------------------------------------------------- the socket
static int gSock = -1;
static uint32_t gSeq;

static int sock_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  (void)ctx;
  uint8_t msg[PIANO_WIFI_8021X_MSG_MAX];
  size_t len = sizeof(struct piano_wifi_8021x_hdr) + body_len + tail_len;
  if (len > sizeof msg) return -EMSGSIZE;
  struct piano_wifi_8021x_hdr hd = { .type = type, .length = (uint16_t)len, .seq = ++gSeq };
  memcpy(msg, &hd, sizeof hd);
  memcpy(msg + sizeof hd, body, body_len);
  if (tail_len) memcpy(msg + sizeof hd + body_len, tail, tail_len);
  ssize_t n = send(gSock, msg, len, 0);
  wipe(msg, sizeof msg);
  return n == (ssize_t)len ? 0 : -errno;
}

static int open_port(void)
{
  int s = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
  if (s < 0) return -errno;
  struct ctl_info info = {0};
  snprintf(info.ctl_name, sizeof info.ctl_name, "%s", PIANO_WIFI_8021X_CONTROL);
  if (ioctl(s, CTLIOCGINFO, &info) != 0) { int e = errno; close(s); return -e; }
  struct sockaddr_ctl addr = { .sc_len = sizeof addr, .sc_family = AF_SYSTEM, .ss_sysaddr = AF_SYS_CONTROL,
                               .sc_id = info.ctl_id, .sc_unit = 0 };
  if (connect(s, (struct sockaddr *)&addr, sizeof addr) != 0) { int e = errno; close(s); return -e; }
  return s;
}

static int run(const char *profile_path, bool once)
{
  struct pmk_state ps = {0};
  load_pmk(profile_path, &ps);   // a profile already there is ready before the first association; none is no reason to exit
  for (int tries = 0; (gSock = open_port()) < 0; tries++) {
    if (tries % 30 == 0) say("the 802.1X port is not there yet (%s): waiting", strerror(-gSock));
    sleep(2);
  }
  say("connected to the 802.1X port");
  sock_send(NULL, PIANO_WIFI_8021X_LINK_QUERY, &(struct piano_wifi_8021x_request){0}, sizeof(struct piano_wifi_8021x_request), NULL, 0);
  struct handshake h = {0};
  struct profile menu_profile = {0};
  bool menu_profile_valid = false;
  uint32_t menu_profile_generation = 0;
  struct timeval tv = { .tv_sec = 1 };
  setsockopt(gSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  time_t associated_at = 0;
  uint32_t nopmk_generation = 0;   // the association whose EAPOL frames found no profile (said once)
  for (;;) {
    uint8_t msg[PIANO_WIFI_8021X_MSG_MAX];
    ssize_t n = recv(gSock, msg, sizeof msg, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (h.state == 0 && associated_at && time(NULL) - associated_at > 10) {
        say("no four-way message 1 within 10 s of the association: leaving (reason 15)");
        sock_send(NULL, PIANO_WIFI_8021X_LEAVE, &(struct piano_wifi_8021x_request){ .generation = h.generation, .reason = 15 },
                  sizeof(struct piano_wifi_8021x_request), NULL, 0);
        associated_at = 0;
      }
      continue;
    }
    if (n <= 0) { say("the port closed (%s)", n < 0 ? strerror(errno) : "end"); break; }
    if ((size_t)n < sizeof(struct piano_wifi_8021x_hdr)) continue;
    struct piano_wifi_8021x_hdr hd;
    memcpy(&hd, msg, sizeof hd);
    const uint8_t *body = msg + sizeof hd;
    size_t body_len = (size_t)n - sizeof hd;
    if (hd.type == PIANO_WIFI_8021X_PROFILE && body_len == sizeof(struct piano_wifi_8021x_profile)) {
      struct piano_wifi_8021x_profile wire;
      memcpy(&wire, body, sizeof wire);
      if (profile_from_wire(&wire, &menu_profile)) {
        menu_profile_valid = true;
        menu_profile_generation = wire.generation;
        if (menu_profile_generation == h.generation && (menu_profile.wpa2 || menu_profile.sae) && !set_pmk_profile(&menu_profile, &ps)) {
          menu_profile_valid = false;
          say("the menu join profile's key could not be derived (generation %u)", wire.generation);
        }
      } else {
        say("the menu join profile message was refused (invalid lengths or security kind)");
      }
      wipe(&wire, sizeof wire);
    } else if (hd.type == PIANO_WIFI_8021X_LINK && body_len >= sizeof(struct piano_wifi_8021x_link)) {
      struct piano_wifi_8021x_link l;
      memcpy(&l, body, sizeof l);
      if (l.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && l.generation != h.generation) {
        wipe(&h, sizeof h);
        h.generation = l.generation;
        memcpy(h.aa, l.bssid, 6);
        memcpy(h.spa, l.own, 6);
        h.akm = l.akm;
        h.key_ver = descriptor_version(l.akm);
        h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
        h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
        memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
        memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
        h.pairwise = l.pairwise; h.group = l.group;
        associated_at = time(NULL);
        say("associated (generation %u, AID %u, %u MHz, pairwise %u, group %u, AKM %u): the four-way handshake's turn",
            l.generation, l.aid, l.freq, l.pairwise, l.group, l.akm);
        if (menu_profile_valid && menu_profile_generation == l.generation && (menu_profile.wpa2 || menu_profile.sae)) {
          if (!set_pmk_profile(&menu_profile, &ps)) {
            menu_profile_valid = false;
            say("the menu join profile's key could not be derived (generation %u)", l.generation);
          }
        } else if (!load_pmk(profile_path, &ps)) {
          say("no usable join profile: the four-way handshake cannot run (generation %u)", l.generation);
        }
        if (h.akm == 8 && ps.sae && ps.sae_psk[0]) {   // the dragonfly PWE and commit, and the exchange it starts
          h.sae_h2e = rsnxe_h2e(h.ap_rsn, h.ap_rsn_len);
          const uint8_t *h2e_ssid = h.sae_h2e ? ps.sae_ssid : NULL;
          if (sae_prepare_commit_for_network(&h.sae, h.aa, h.spa, (const uint8_t *)ps.sae_psk, strlen(ps.sae_psk),
                                             h2e_ssid, ps.sae_ssid_len, NULL, NULL) == 0) {
            h.sae_commit = true;
            int rc = sae_send_commit(sock_send, NULL, &h);
            say("SAE commit %s (group 19, %s, %u bytes): %d",
                rc == 0 ? "sent" : "NOT sent", h.sae_h2e ? "H2E" : "hunting-and-pecking",
                PIANO_WIFI_8021X_AUTH_COMMIT_BYTES, rc);
          } else {
            say("the SAE commit could not be prepared (generation %u)", l.generation);
          }
        }
      } else if (l.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && l.generation == h.generation && h.generation) {
        // The same association's later LINK message (a WPA3-SAE join's exchange armed this generation first): the RSN
        // elements it names now are the association request's own — the exchange's PMKID rides the element once the
        // exchange produced one, and the four-way's message 2 must carry exactly those bytes, so the cached ones move.
        size_t ap = l.ap_rsn_len <= sizeof h.ap_rsn ? l.ap_rsn_len : 0;
        size_t own = l.own_rsn_len <= sizeof h.own_rsn ? l.own_rsn_len : 0;
        if (ap != h.ap_rsn_len || own != h.own_rsn_len || memcmp(h.ap_rsn, l.ap_rsn, ap) != 0 ||
            memcmp(h.own_rsn, l.own_rsn, own) != 0) {
          h.ap_rsn_len = ap;
          h.own_rsn_len = own;
          memcpy(h.ap_rsn, l.ap_rsn, ap);
          memcpy(h.own_rsn, l.own_rsn, own);
          say("the association's RSN elements refreshed (%zu and %zu bytes)", ap, own);
        }
      } else if (l.state == PIANO_WIFI_8021X_STATE_AUTHORIZED) {
        say("the port is open (generation %u)", l.generation);
      } else if (l.state == PIANO_WIFI_8021X_STATE_IDLE) {
        say("not associated (generation %u, reason %u)", l.generation, l.reason);
        wipe(h.ptk, sizeof h.ptk);
        sae_clear(&h.sae);
        h.sae_commit = h.sae_verified = false;
        h.state = 0; associated_at = 0;
        if (once && h.generation) break;
      }
    } else if (hd.type == PIANO_WIFI_8021X_EAPOL_RX && body_len >= sizeof(struct piano_wifi_8021x_eapol)) {
      struct piano_wifi_8021x_eapol e;
      memcpy(&e, body, sizeof e);
      if (e.generation != h.generation || sizeof e + e.pdu_len > body_len) continue;
      if (h.akm != 8 && !ps.have) {   // a PSK profile may have come after the association
        if (menu_profile_valid && menu_profile_generation == h.generation) set_pmk_profile(&menu_profile, &ps);
        else load_pmk(profile_path, &ps);
        if (!ps.have && nopmk_generation != h.generation) {
          say("an EAPOL frame came, but there is no usable join profile: dropped (generation %u)", h.generation);
          nopmk_generation = h.generation;
        }
      }
      int rc = on_eapol(ps.have ? ps.pmk : NULL, &h, body + sizeof e, e.pdu_len, sock_send, NULL);
      if (rc == 1) {
        int ra = send_request(sock_send, NULL, PIANO_WIFI_8021X_AUTHORIZE, h.generation, 0);
        say("authorize sent: %d", ra);
        associated_at = 0;
      } else if (rc < 0) {
        send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 15);
        say("left the association (generation %u)", h.generation);
        associated_at = 0;
      }
    } else if (hd.type == PIANO_WIFI_8021X_AUTH_RX && body_len == sizeof(struct piano_wifi_8021x_auth)) {
      struct piano_wifi_8021x_auth a;
      memcpy(&a, body, sizeof a);
      int rc = on_auth_rx(&h, &a, sock_send, NULL);
      wipe(&a, sizeof a);
      if (rc < 0) {
        say("the SAE exchange failed (generation %u)", h.generation);
        associated_at = 0;
      }
    } else if (hd.type == PIANO_WIFI_8021X_RESULT && body_len >= sizeof(struct piano_wifi_8021x_result)) {
      struct piano_wifi_8021x_result r;
      memcpy(&r, body, sizeof r);
      if (r.status) say("request %u (seq %u): status %d, detail %u", r.request, hd.seq, r.status, r.detail);
    }
    wipe(msg, sizeof msg);
  }
  wipe(&ps, sizeof ps);
  wipe(&menu_profile, sizeof menu_profile);
  wipe(&h, sizeof h);
  return 0;
}

// --------------------------------------------------------------------------------------------------------- self-test
static int gFails;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) gFails++; }

static int hexeq(const uint8_t *b, const char *hex)
{
  for (size_t i = 0; hex[2 * i]; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); if (b[i] != v) return 0; }
  return 1;
}

// A model authenticator for the self-test: holds what it sent and what came back.
struct model {
  uint8_t pmk[32], aa[6], spa[6], anonce[32], gtk[16];
  uint8_t last[PIANO_WIFI_8021X_EAPOL_MAX];
  size_t last_len;
  int eapol_tx, keys, key_group_index;
  uint8_t tk[16], gtk_got[16];
  uint8_t akm;                                  // 0: the WPA2 (SHA-1) suite; 8: the SAE (SHA-256) suite
  int igtk_keys, igtk_key_index;
  uint64_t igtk_rsc;
  uint8_t igtk_got[16];
  int fail_igtk;                                // 1: refuse the IGTK install (the kext cannot take a cipher 7 key)
  int auth_tx;                                  // the SAE relay lane's AUTH_TX (the kext drives the frames)
  uint16_t auth_tx_transaction, auth_tx_pmkid_len, auth_tx_status;
  uint8_t auth_tx_payload[PIANO_WIFI_8021X_AUTH_PAYLOAD_MAX];
  size_t auth_tx_len;
  uint8_t auth_tx_pmkid[PIANO_WIFI_8021X_AUTH_PMKID_BYTES];
};

static int model_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  struct model *m = ctx;
  if (type == PIANO_WIFI_8021X_EAPOL_TX) { memcpy(m->last, tail, tail_len); m->last_len = tail_len; m->eapol_tx++; }
  if (type == PIANO_WIFI_8021X_AUTH_TX) {
    const struct piano_wifi_8021x_auth *a = body;
    m->auth_tx++;
    m->auth_tx_transaction = a->transaction;
    m->auth_tx_status = a->status;
    m->auth_tx_len = a->payload_len;
    memcpy(m->auth_tx_payload, a->payload, a->payload_len);
    m->auth_tx_pmkid_len = a->pmkid_len;
    if (a->pmkid_len) memcpy(m->auth_tx_pmkid, a->pmkid, a->pmkid_len);
  }
  if (type == PIANO_WIFI_8021X_KEY) {
    const struct piano_wifi_8021x_key *k = body;
    if (k->group && k->cipher == 7) {           // the IGTK: BIP-CMAC-128
      if (m->fail_igtk) return -1;
      memcpy(m->igtk_got, k->key, 16);
      m->igtk_key_index = k->index;
      m->igtk_rsc = k->rsc;
      m->igtk_keys++;
    } else if (k->group) { memcpy(m->gtk_got, k->key, 16); m->key_group_index = k->index; }
    else memcpy(m->tk, k->key, 16);
    m->keys++;
  }
  (void)body_len;
  return 0;
}

static int self_test(void)
{
  printf("piano-wifi-supplicant self-test\n");
  struct profile invalid = {.ssid = "IEEE", .ssid_len = 4, .wpa2 = true};
  memset(invalid.psk, 'a', 64);
  invalid.psk[63] = 'z';
  struct pmk_state bad = {0};
  check(!set_pmk_profile(&invalid, &bad) && !bad.have, "raw PSK requires two hex digits per byte");
  invalid.psk[63] = 'F';
  check(set_pmk_profile(&invalid, &bad) && bad.pmk[0] == 0xaa && bad.pmk[31] == 0xaf,
        "raw PSK decodes lower and upper case hex");
  wipe(&bad, sizeof bad);
  wipe(&invalid, sizeof invalid);
  static const uint8_t text[] = "ssid=fixture\r\nsecurity=wpa2-psk\r\npsk=fixture-only\r\n";
  struct profile parsed;
  check(!parse_profile(text, sizeof text - 1, &parsed) && parsed.ssid_len == 7 &&
        !strcmp(parsed.psk, "fixture-only"), "complete profile uses shared parsing rules");
  check(parse_profile(text, sizeof text - 2, &parsed) != NULL &&
        parse_profile(text, 0, &parsed) != NULL, "truncated and empty profiles are refused");
  wipe(&parsed, sizeof parsed);
  // A profile whose final line is a 16-byte truncated "security=w..." at the very end of the 4096-byte buffer: the
  // exact-length check must skip it before the value comparison reads past the line (and past buf) -- this test is
  // only meaningful under ASan, which the host run builds with. The full 17-byte line in the same place still works.
  {
    uint8_t big[4096];
    memcpy(big, "ssid=fixture\r\npsk=fixture-only\r\n", 31);
    memset(big + 31, '\n', sizeof big - 31);
    memcpy(big + sizeof big - 16, "security=wpa3-sa", 16);
    check(parse_profile(big, sizeof big, &parsed) != NULL, "a short trailing security= line is refused, not overread");
    wipe(&parsed, sizeof parsed);
    memcpy(big + sizeof big - 18, "security=wpa3-sae", 17);   // the same line, complete, with its final newline
    big[sizeof big - 1] = '\n';                     // the truncated line above ate the newline: put it back
    check(!parse_profile(big, sizeof big, &parsed) && parsed.sae,
          "the exact 17-byte security line at the buffer's end still parses as SAE");
    wipe(&parsed, sizeof parsed);
    wipe(big, sizeof big);
  }
  struct piano_wifi_8021x_profile wire = {.version = PIANO_WIFI_8021X_PROFILE_VERSION, .ssid_len = 1,
                                          .security = 1, .psk_len = 9, .psk = "fixture1"};
  check(!profile_from_wire(&wire, &parsed), "a wire passphrase with an embedded NUL is refused");
  // IEEE 802.11-2020 annex J.4 (PSK mapping): passphrase "password", SSID "IEEE".
  uint8_t pmk[32];
  check(pmk_from_passphrase("password", (const uint8_t *)"IEEE", 4, pmk) == 0 &&
        hexeq(pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"), "PBKDF2: the PSK mapping's published vector");
  // RFC 3394 4.1: KEK 000102..0f wraps 00112233..ff.
  uint8_t kek[16], key[16], wrapped[24], back[16];
  for (int i = 0; i < 16; i++) { kek[i] = (uint8_t)i; key[i] = (uint8_t)(0x11 * i); }
  size_t wl = sizeof wrapped, bl = sizeof back;
  check(aes_wrap(kek, 16, key, 16, wrapped, &wl) == 0 && wl == 24 && hexeq(wrapped, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"),
        "AES key wrap: RFC 3394's 128-bit vector");
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) == 0 && bl == 16 && !memcmp(back, key, 16), "AES key unwrap gives it back");
  wrapped[3] ^= 1;
  bl = sizeof back;
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) != 0, "AES key unwrap refuses a changed block");

  // A full exchange against the model authenticator.
  struct model m = {0};
  memcpy(m.pmk, pmk, 32);
  for (int i = 0; i < 6; i++) { m.aa[i] = (uint8_t)(0x02 + i); m.spa[i] = (uint8_t)(0x12 + i); }
  arc4random_buf(m.anonce, 32);
  arc4random_buf(m.gtk, 16);
  struct handshake h = {0};
  h.generation = 7;
  h.akm = 2;
  h.key_ver = 2;
  memcpy(h.aa, m.aa, 6); memcpy(h.spa, m.spa, 6);
  const uint8_t rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};
  memcpy(h.ap_rsn, rsn, sizeof rsn); h.ap_rsn_len = sizeof rsn;
  memcpy(h.own_rsn, rsn, sizeof rsn); h.own_rsn_len = sizeof rsn;
  h.pairwise = 4; h.group = 4;
  uint8_t f[512], replay[8] = {0, 0, 0, 0, 0, 0, 0, 1}, zero16[16] = {0};
  size_t n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK, replay, m.anonce, NULL, 0, zero16, 0);
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && m.eapol_tx == 1 && h.state == 1, "message 1 answered with message 2");
  // The model derives the same PTK from message 2's SNonce and checks its MIC.
  struct handshake a = h;
  memcpy(a.snonce, m.last + K_NONCE, 32);
  memcpy(a.anonce, m.anonce, 32);
  derive_ptk(m.pmk, &a);
  uint8_t mic[16];
  mic_of(a.ptk, m.last, m.last_len, mic, 0);
  check(!memcmp(mic, m.last + K_MIC, 16) && be16(m.last + K_INFO) == (2 | KI_PAIRWISE | KI_MIC), "message 2's MIC verifies at the authenticator");
  check(be16(m.last + K_DATALEN) == sizeof rsn && !memcmp(m.last + K_DATA, rsn, sizeof rsn), "message 2 carries our RSN element");
  // Message 3: the RSN element and the GTK KDE, wrapped with the KEK, padded to a multiple of 8.
  uint8_t kd[64]; size_t kl = 0;
  memcpy(kd, rsn, sizeof rsn); kl = sizeof rsn;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  uint8_t wk[96]; size_t wkl = sizeof wk;
  check(aes_wrap(a.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "the model wraps message 3's key data");
  replay[7] = 2;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk, 0);
  f[K_RSC] = 5;   // a receive sequence counter of 5
  mic_of(a.ptk, f, n, f + K_MIC, 0);
  int r3 = on_eapol(pmk, &h, f, n, model_send, &m);
  check(r3 == 1 && m.eapol_tx == 2 && h.state == 2, "message 3 checked and answered with message 4");
  mic_of(a.ptk, m.last, m.last_len, mic, 0);
  check(!memcmp(mic, m.last + K_MIC, 16) && be16(m.last + K_INFO) == (2 | KI_PAIRWISE | KI_MIC | KI_SECURE), "message 4's MIC verifies");
  check(m.keys == 2 && !memcmp(m.tk, a.ptk + 32, 16) && !memcmp(m.gtk_got, m.gtk, 16) && m.key_group_index == 1,
        "the pairwise key and the group key (index 1) handed over");
  // A message 3 with a wrong MIC is refused; a changed RSN element makes the client leave.
  struct handshake h2 = h; h2.state = 1; h2.replay_seen = false; h2.bad_mic = 0;
  replay[7] = 3;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk, 0);
  f[K_MIC] ^= 1;
  check(on_eapol(pmk, &h2, f, n, model_send, &m) == 0 && h2.state == 1, "a message 3 with a wrong MIC is ignored");
  struct handshake h3 = h; h3.state = 1; h3.replay_seen = false; h3.ap_rsn[3] ^= 1;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk, 0);
  check(on_eapol(pmk, &h3, f, n, model_send, &m) < 0, "a message 3 whose RSN element differs from the beacon's makes the client leave");
  // A replayed message 3 (same counter) is ignored.
  replay[7] = 2;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk, 0);
  int before = m.eapol_tx;
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && m.eapol_tx == before, "a replayed message 3 is ignored");
  // Group rekey.
  uint8_t gtk2[16]; arc4random_buf(gtk2, 16);
  kl = 0; kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 2; kd[kl++] = 0;
  memcpy(kd + kl, gtk2, 16); kl += 16;
  wkl = sizeof wk;
  aes_wrap(a.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 4;
  n = build_key(f, 2, 2 | KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED, replay, NULL, wk, (uint16_t)wkl, a.ptk, 0);
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && !memcmp(m.gtk_got, gtk2, 16) && m.key_group_index == 2 &&
        be16(m.last + K_INFO) == (2 | KI_MIC | KI_SECURE), "a group rekey answered with group message 2 and the new key (index 2)");

  // ---- WPA3-SAE: the profile's grammar, the dragonfly exchange, the AKM 8 four-way ----
  static const uint8_t sae_text[] = "ssid=fixture\r\nsecurity=wpa3-sae\r\npsk=fixture-sae\r\n";
  struct profile sae_prof;
  check(!parse_profile(sae_text, sizeof sae_text - 1, &sae_prof) && sae_prof.sae &&
        !strcmp(sae_prof.psk, "fixture-sae"), "a security=wpa3-sae profile parses with the shared rules");
  check(parse_profile(sae_text, sizeof sae_text - 2, &sae_prof) != NULL, "a truncated SAE profile is refused");
  struct pmk_state sps = {0};
  check(set_pmk_profile(&sae_prof, &sps) && sps.sae && !sps.have && !strcmp(sps.sae_psk, "fixture-sae"),
        "an SAE passphrase keeps itself for the exchange (no PBKDF2 PMK)");
  wipe(&sps, sizeof sps);
  memcpy(sae_prof.psk, "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff", 65);
  check(!set_pmk_profile(&sae_prof, &sps) && !sps.have, "a raw PMK cannot enter SAE");
  sae_prof.sae = false;
  sae_prof.wpa2 = true;
  check(set_pmk_profile(&sae_prof, &sps) && sps.have && sps.pmk[0] == 0x00 && sps.pmk[31] == 0xff,
        "the same raw PMK remains usable with WPA2-PSK");
  sae_prof.sae = true;
  sae_prof.wpa2 = false;
  sae_prof.psk[0] = 'z';
  check(set_pmk_profile(&sae_prof, &sps) && !sps.have && !memcmp(sps.sae_psk, sae_prof.psk, 65),
        "a non-hex 64-byte SAE password stays byte-for-byte intact");
  static const uint8_t sae_literal[] = "ssid=fixture\nsecurity=wpa3-sae\npsk=fixture\"\\\xc3\xa9\n";
  check(!parse_profile(sae_literal, sizeof sae_literal - 1, &sae_prof) &&
        set_pmk_profile(&sae_prof, &sps) && !strcmp(sps.sae_psk, "fixture\"\\\xc3\xa9"),
        "SAE uses the original quote, backslash and UTF-8 password bytes");
  wipe(&sps, sizeof sps);
  wipe(&sae_prof, sizeof sae_prof);

  // RFC 4493 section 4, covering empty, complete, and partial final blocks.
  {
    const uint8_t key[] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    const uint8_t input[] = {
      0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
      0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
      0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
      0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10,
    };
    uint8_t tag[16];
    check(aes_cmac(key, input, 0, tag) && hexeq(tag, "bb1d6929e95937287fa37d129b756746"), "AES-CMAC RFC 4493 example 1");
    check(aes_cmac(key, input, 16, tag) && hexeq(tag, "070a16b46b4d4144f79bdd9dd04a287c"), "AES-CMAC RFC 4493 example 2");
    check(aes_cmac(key, input, 40, tag) && hexeq(tag, "dfa66747de9ae63030ca32611497c827"), "AES-CMAC RFC 4493 example 3");
    check(aes_cmac(key, input, 64, tag) && hexeq(tag, "51f0bebf7e3b9d92fc49741779363cfe"), "AES-CMAC RFC 4493 example 4");
  }

  // SAE message 2, independently signed with OpenSSL AES-128-CMAC.
  {
    const uint8_t kck[] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    const uint8_t counter[8] = {0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t rsn[] = {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 8, 192, 0};
    uint8_t frame[K_DATA + sizeof rsn], nonce[32];
    for (unsigned i = 0; i < sizeof nonce; ++i) nonce[i] = (uint8_t)(i + 33);
    gEapolVersion = 2;
    check(build_key(frame, 0, KI_PAIRWISE | KI_MIC, counter, nonce, rsn, sizeof rsn, kck, true) == sizeof frame &&
          hexeq(frame + K_MIC, "bc172da2eab1701d9002142fea99ddec"), "SAE EAPOL-Key MIC matches independent AES-CMAC");
  }

  // HMAC-SHA256: RFC 4231's first two cases (the SAE confirm and KDF helper).
  uint8_t mac[32];
  {
    uint8_t k[20];
    memset(k, 0x0b, 20);
    sae_hmac256(k, 20, (const uint8_t *)"Hi There", 8, mac);
    check(hexeq(mac, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"), "HMAC-SHA256: RFC 4231 case 1");
  }
  sae_hmac256((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, mac);
  check(hexeq(mac, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "HMAC-SHA256: RFC 4231 case 2");

  // KDF-256: the IEEE 802.11-2020 12.7.1.2 framing (LE16 counter from 1, no separator, LE16 length in bits), pinned
  // against an independent implementation of the same framing (hostap's hmac_sha256_kdf inputs for its first case).
  sae_kdf256((const uint8_t *)"abc", 3, "KDF test", (const uint8_t *)"data", 4, mac, 32);
  check(hexeq(mac, "9efd6eb02758cb7370a86f8a305375d41f8f21c2e47447f584f7d2291143d4d4"), "KDF-256: the 802.11-2020 framing");
  uint8_t mac48[48];
  sae_kdf256((const uint8_t *)"secret", 6, "label", (const uint8_t *)"seed", 4, mac48, 48);   // two blocks: counter 1, 2
  check(hexeq(mac48, "f8c5308f1a50a6f61dfb557ffaec913055698a79c2d569b57c53d1c9d47e1d06223f820d65c3d102778d1e8a19fc139b"),
        "KDF-256: a 384-bit output counts its blocks");
  wipe(mac48, sizeof mac48);

  // The SAE exchange on fixed inputs, against values an independent implementation of the same 802.11 formulas
  // produced (the P-256 arithmetic itself is pinned by RFC 5903 in SaeP256's checks... through this exchange's use
  // of it: the commit's scalar and element, K, keyseed, KCK, PMK, PMKID and both confirms all match it).
  static const uint8_t ap_mac[6] = {2, 3, 4, 5, 6, 7}, sta_mac[6] = {0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
  static const uint8_t sae_pw[] = "fixture-sae";
  static const uint8_t rand_a[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                     17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
  static const uint8_t rand_b[32] = {0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d,
                                     0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
                                     0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60};
  static const uint8_t mask_a[32] = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d,
                                     0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
                                     0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40};
  static const uint8_t mask_b[32] = {0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d,
                                     0x6e, 0x6f, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
                                     0x7b, 0x7c, 0x7d, 0x7e, 0x7f, 0x80};
  struct sae sa, sb;
  check(sae_prepare_commit_seeded(&sa, ap_mac, sta_mac, sae_pw, strlen((char *)sae_pw), rand_a, mask_a) == 0, "the client prepares its SAE commit");
  check(sae_prepare_commit_seeded(&sb, sta_mac, ap_mac, sae_pw, strlen((char *)sae_pw), rand_b, mask_b) == 0, "the model peer prepares its commit");
  check(hexeq(sa.own_scalar, "222426282a2c2e30323436383a3c3e40424446484a4c4e50525456585a5c5e60") &&
        hexeq(sa.own_element, "f14acb11acab764bad501623a12b68913fd8280db6af724438be402c8ca271ee8"
                              "896d7dfa9b8d7c79acc519a22207a27449eb4ac4abe81290c961389a5e8b642"),
        "the client's commit (scalar, element) matches the golden vectors");
  check(sae_commit_check(&sa, sb.own_scalar, sb.own_element) == 0 && sae_commit_check(&sb, sa.own_scalar, sa.own_element) == 0,
        "each side accepts the other's commit (scalar in range, element on the curve)");
  check(sae_process_commit(&sa) == 0 && sae_process_commit(&sb) == 0, "K, keyseed, KCK, PMK and PMKID derive");
  check(hexeq(sa.pmk, "463956a24ee61f66a87565d57551280c47b0a651c6b30215edcad25106aa1456") &&
        hexeq(sa.pmkid, "c4c8ccd0d4d8dce0e4e8ecf0f4f8fd01") &&
        hexeq(sa.keyseed, "f50532c73a217bf86e6cec5bafc1261d737eb0540e1112a3121fb0d0ababae49"),
        "the golden keyseed, PMK and PMKID (the PMKID is the scalar-sum's first 16 bytes, 802.11-2020)");
  check(!memcmp(sa.kck, sb.kck, 32) && !memcmp(sa.pmk, sb.pmk, 32) && !memcmp(sa.pmkid, sb.pmkid, 16),
        "both peers hold the same KCK, PMK and PMKID");
  uint8_t sca[34], scb[34];
  check(sae_write_confirm(&sa, sca) == 0 && sca[0] == 1 && sca[1] == 0 &&
        hexeq(sca + 2, "9b4db59ca43aec3e84c082ff60646fa5cfc7dec359c34054349e8cf9401f0aa9") &&
        sae_check_confirm(&sb, sca) == 0, "the client's confirm (send-confirm 1): the golden vector, verified at the peer");
  check(sae_write_confirm(&sb, scb) == 0 && sae_check_confirm(&sa, scb) == 0, "the peer's confirm verifies at the client");
  scb[10] ^= 1;
  check(sae_check_confirm(&sa, scb) != 0, "a tampered confirm is refused (constant time)");
  check(sae_write_confirm(&sb, scb) == 0 && scb[0] == 2, "the send-confirm counter counts");
  check(sae_commit_check(&sa, sa.own_scalar, sa.own_element) == -2, "a reflected commit is silently discarded");
  // The point-addition degeneracies: P + P is the doubling (not infinity), P + (-P) is infinity, and a peer commit
  // of scalar r-2 with element -2*PWE -- peer-scalar*PWE and the commit element being the same point -- goes through
  // the doubling and still derives its keys.
  {
    fe px, py, ax, ay, bx, by, cx, cy, dx, dy;
    pt_affine(px, py, &sa.pwe);
    sae_pt pwe = sa.pwe, npwe, s, d, m2;
    memcpy(npwe.x, px, sizeof px); fe_neg(npwe.y, py);   // -PWE: the same x, the negated y (Montgomery form kept)
    memcpy(npwe.z, sae_one, sizeof npwe.z);
    static const uint32_t two[8] = { 2, 0, 0, 0, 0, 0, 0, 0 };
    pt_add(&s, &pwe, &pwe);                           // the S1 == S2 degeneracy: the sum is 2*P
    pt_dbl(&d, &pwe);
    pt_scalar_mult(&m2, two, &pwe);
    pt_affine(ax, ay, &s); pt_affine(bx, by, &d); pt_affine(cx, cy, &m2);
    check(!pt_is_inf(&s) && fe_eq(ax, bx) && fe_eq(ay, by) && fe_eq(ax, cx) && fe_eq(ay, cy),
          "P + P is the doubling (2*P, also as the scalar 2 gives it), not infinity");
    pt_add(&s, &pwe, &npwe);                          // the S1 != S2 degeneracy: the sum is the identity
    check(pt_is_inf(&s), "P + (-P) is the point at infinity");
    static const uint8_t edge_scalar[32] = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff,
                                            0xff, 0xff, 0xff, 0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9,
                                            0xca, 0xc2, 0xfc, 0x63, 0x25, 0x4f};
    uint8_t edge_element[64];
    pt_affine(dx, dy, &d);                            // 2*PWE, then its negation: the commit element -2*PWE
    fe_neg(dy, dy);
    fe_to_bytes(edge_element, dx);
    fe_to_bytes(edge_element + 32, dy);
    check(hexeq(edge_element, "a5098412689c614b63f4a60908eb71695e8df39d3b90ea000f704c5aad9026ee"
                              "fb899df5a830cd97d5ea17d340e85165f553f3deaf6282d0367c6af12620ca10"),
          "the -2*PWE element matches the reference");
    struct sae se;
    check(sae_prepare_commit_seeded(&se, ap_mac, sta_mac, sae_pw, strlen((char *)sae_pw), rand_a, mask_a) == 0 &&
          sae_commit_check(&se, edge_scalar, edge_element) == 0, "a commit of scalar r-2 and element -2*PWE is accepted");
    check(sae_process_commit(&se) == 0 &&
          hexeq(se.keyseed, "8c123894404a7a0a93a3e06eb97573cf464fe4f9552f9f208a892281d10cd049") &&
          hexeq(se.pmk, "27ff1fd226f663b39a6efd47aeff15629849b3754db3f254b0304b70700ab28c"),
          "its K step (P + P) derives the reference's keyseed and PMK");
    sae_clear(&se);
  }
  {
    uint8_t badsc[32], belle[64];
    memset(badsc, 0, 32);
    check(sae_commit_check(&sa, badsc, sb.own_element) == -1, "a commit-scalar of 0 is refused");
    badsc[31] = 1;
    check(sae_commit_check(&sa, badsc, sb.own_element) == -1, "a commit-scalar of 1 is refused");
    uint8_t rmax[32];
    memset(rmax, 0xff, 32);
    check(sae_commit_check(&sa, rmax, sb.own_element) == -1, "a commit-scalar of 2^256-1 is refused");
    static const uint8_t order[32] = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9,
                                      0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51};
    check(sae_commit_check(&sa, order, sb.own_element) == -1, "a commit-scalar of r is refused");
    memcpy(belle, sb.own_element, 64);
    belle[63] ^= 1;
    check(sae_commit_check(&sa, sb.own_scalar, belle) == -1, "an off-curve element is refused");
    belle[0] = 0xff;
    check(sae_commit_check(&sa, sb.own_scalar, belle) == -1, "an element coordinate at or above p is refused");
  }
  {
    static const uint8_t other_pw[] = "fixture-sae2";
    struct sae sw;
    check(sae_prepare_commit_seeded(&sw, sta_mac, ap_mac, other_pw, strlen((char *)other_pw), rand_b, mask_b) == 0 &&
          sae_commit_check(&sw, sa.own_scalar, sa.own_element) == 0 && sae_process_commit(&sw) == 0 &&
          sae_write_confirm(&sw, scb) == 0 && sae_check_confirm(&sa, scb) != 0,
          "a peer with a different password derives keys but its confirm does not verify");
  }
  sae_clear(&sa);
  sae_clear(&sb);

  // The auth-frame relay (the kext's AUTH_TX/AUTH_RX, driven both ways): the commit payload names the group first (little
  // endian 19, 98 bytes whole), the peer's commit checked and processed answers with the client's confirm (the exchange's
  // PMKID riding it), the peer's confirm verifies — and every other shape is refused, no frame of it sent, the link left.
  {
    struct handshake hr = {0};
    hr.generation = 21;
    hr.akm = 8;
    check(sae_prepare_commit_seeded(&hr.sae, sta_mac, ap_mac, sae_pw, strlen((char *)sae_pw), rand_a, mask_a) == 0,
          "the relay lane's client prepares its commit");
    hr.sae_commit = true;
    struct sae sp;
    check(sae_prepare_commit_seeded(&sp, ap_mac, sta_mac, sae_pw, strlen((char *)sae_pw), rand_b, mask_b) == 0,
          "the relay lane's model peer prepares its commit");
    m.auth_tx = 0;
    check(sae_send_commit(model_send, &m, &hr) == 0 && m.auth_tx == 1 &&
          m.auth_tx_transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT,
          "the client's commit goes out as AUTH_TX");
    check(m.auth_tx_len == 98 && m.auth_tx_payload[0] == 19 && m.auth_tx_payload[1] == 0 &&
          !memcmp(m.auth_tx_payload + 2, hr.sae.own_scalar, 32) && !memcmp(m.auth_tx_payload + 34, hr.sae.own_element, 64),
          "the commit's payload is the 2-byte group id, then the scalar, then the element (98 bytes)");
    check(sae_commit_check(&sp, m.auth_tx_payload + 2, m.auth_tx_payload + 34) == 0 && sae_process_commit(&sp) == 0,
          "the model peer takes the client's commit from the wire and derives its keys");
    struct piano_wifi_8021x_auth rx = { .generation = 21, .transaction = PIANO_WIFI_8021X_AUTH_TX_COMMIT, .payload_len = 98 };
    rx.payload[0] = 19;
    memcpy(rx.payload + 2, sp.own_scalar, 32);
    memcpy(rx.payload + 34, sp.own_element, 64);
    int before = m.auth_tx;
    check(on_auth_rx(&hr, &rx, model_send, &m) == 0 && hr.sae.state == 2 && m.auth_tx == before + 1 &&
          m.auth_tx_transaction == PIANO_WIFI_8021X_AUTH_TX_CONFIRM && m.auth_tx_len == 34 && m.auth_tx_pmkid_len == 16 &&
          !memcmp(m.auth_tx_pmkid, hr.sae.pmkid, 16),
          "the peer's commit taken: the client's confirm answers as AUTH_TX, the PMKID riding it");
    uint8_t pc[34];
    check(sae_write_confirm(&sp, pc) == 0, "the model peer writes its confirm");
    struct piano_wifi_8021x_auth rx2 = { .generation = 21, .transaction = PIANO_WIFI_8021X_AUTH_TX_CONFIRM, .payload_len = 34 };
    memcpy(rx2.payload, pc, 34);
    const uint8_t unrelated_pmk[32] = {0};
    const uint8_t first_replay[8] = {0, 0, 0, 0, 0, 0, 0, 1};
    uint8_t first[K_DATA];
    size_t first_len = build_key(first, 0, KI_PAIRWISE | KI_ACK, first_replay, rand_b, NULL, 0, unrelated_pmk, 1);
    struct model relay_eapol = {0};
    check(on_eapol(unrelated_pmk, &hr, first, first_len, model_send, &relay_eapol) == 0 &&
          relay_eapol.eapol_tx == 0, "EAPOL cannot use a profile PMK before the peer confirm verifies");
    struct handshake rejected = hr;
    struct piano_wifi_8021x_auth wrong = rx2;
    wrong.payload[10] ^= 1;
    check(on_auth_rx(&rejected, &wrong, model_send, &m) < 0 && !rejected.sae_verified &&
          m.auth_tx_transaction == PIANO_WIFI_8021X_AUTH_TX_MISMATCH && m.auth_tx_len == 0,
          "the local verifier reports a bad confirm without sending an air frame");
    wipe(&rejected, sizeof rejected);
    check(on_auth_rx(&hr, &rx2, model_send, &m) == 0 &&
          m.auth_tx_transaction == PIANO_WIFI_8021X_AUTH_TX_VERIFIED && m.auth_tx_len == 0 && m.auth_tx_pmkid_len == 0,
          "the local verifier reports a good confirm without sending an air frame");
    check(on_eapol(unrelated_pmk, &hr, first, first_len, model_send, &relay_eapol) == 0 &&
          relay_eapol.eapol_tx == 1, "the verified exchange answers EAPOL message 1");
    struct handshake expected = hr;
    derive_ptk(sp.pmk, &expected);
    check(!memcmp(hr.ptk, expected.ptk, sizeof hr.ptk), "EAPOL derives its PTK from the authenticated peer's PMK");
    wipe(&expected, sizeof expected);
    before = m.auth_tx;
    check(on_auth_rx(&hr, &rx2, model_send, &m) == 0 && m.auth_tx == before,
          "a repeated peer confirm produces no second verdict");
    struct piano_wifi_8021x_auth rx3 = rx;
    rx3.status = 13;
    check(on_auth_rx(&hr, &rx3, model_send, &m) < 0, "a peer commit with a refusal status leaves");
    struct piano_wifi_8021x_auth rx4 = rx;
    rx4.payload[1] = 20;
    check(on_auth_rx(&hr, &rx4, model_send, &m) < 0, "a peer commit of another group is refused");
    struct piano_wifi_8021x_auth rx5 = rx;
    rx5.payload_len = 96;
    check(on_auth_rx(&hr, &rx5, model_send, &m) < 0, "a peer commit without the group field is refused");
    struct piano_wifi_8021x_auth rx6 = rx;
    rx6.generation = 20;
    check(on_auth_rx(&hr, &rx6, model_send, &m) == 0 && m.auth_tx == before,
          "another association's frame is not this exchange's, and nothing refused sends a frame");
    sae_clear(&hr.sae);
    sae_clear(&sp);
    wipe(&hr, sizeof hr);
    wipe(pc, sizeof pc);
  }

  // Known P-256 group-19 ECDH result, RFC 5903 section 8.1.
  {
    const uint32_t scalar[8] = {0x862d1433u, 0xc62a9c57u, 0xafe84049u, 0x44e9aab8u,
                                0xa2316de5u, 0x70a292dau, 0x10d9ac3fu, 0xc88f01f5u};
    const uint8_t peer_x[32] = {
      0xd1,0x2d,0xfb,0x52,0x89,0xc8,0xd4,0xf8,0x12,0x08,0xb7,0x02,0x70,0x39,0x8c,0x34,
      0x22,0x96,0x97,0x0a,0x0b,0xcc,0xb7,0x4c,0x73,0x6f,0xc7,0x55,0x44,0x94,0xbf,0x63,
    };
    const uint8_t peer_y[32] = {
      0x56,0xfb,0xf3,0xca,0x36,0x6c,0xc2,0x3e,0x81,0x57,0x85,0x4c,0x13,0xc5,0x8d,0x6a,
      0xac,0x23,0xf0,0x46,0xad,0xa3,0x0f,0x83,0x53,0xe7,0x4f,0x33,0x03,0x98,0x72,0xab,
    };
    sae_pt peer, shared;
    fe_from_bytes(peer.x, peer_x);
    fe_from_bytes(peer.y, peer_y);
    memcpy(peer.z, sae_one, sizeof peer.z);
    pt_scalar_mult(&shared, scalar, &peer);
    fe x, y;
    uint8_t wire_x[32], wire_y[32];
    pt_affine(x, y, &shared);
    fe_to_bytes(wire_x, x);
    fe_to_bytes(wire_y, y);
    check(hexeq(wire_x, "d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de") &&
          hexeq(wire_y, "522bde0af0d8585b8def9c183b5ae38f50235206a8674ecb5d98edb20eb153a2"), "P-256 RFC 5903 shared point");
    // The upstream EC suite also checks order*P, (order-1)*P and infinity.
    pt_scalar_mult(&shared, sae_r, &peer);
    check(pt_is_inf(&shared), "the group order times an RFC 5903 point is infinity");
  }

  // H2E on the production relay. The PWE fixture was generated by pinned wpa_supplicant 2.12 using Ath12kWifi's EC backend.
  {
    const uint8_t own[] = {2, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t peer[] = {2, 0x66, 0x77, 0x88, 0x99, 0xaa};
    const uint8_t name[] = "fixture-h2e", password[] = "fixture-password";
    struct handshake station = {.generation = 22, .akm = 8, .sae_commit = true, .sae_h2e = true};
    struct sae authenticator;
    struct model h2e_model = {0};
    check(sae_prepare_commit_for_network(&station.sae, own, peer, password, sizeof password - 1, name, sizeof name - 1,
                                         rand_a, mask_a) == 0 &&
          sae_prepare_commit_for_network(&authenticator, peer, own, password, sizeof password - 1, name, sizeof name - 1,
                                         rand_b, mask_b) == 0, "both group-19 H2E peers prepare a commit");
    fe x, y;
    uint8_t coordinates[64];
    pt_affine(x, y, &station.sae.pwe);
    fe_to_bytes(coordinates, x);
    fe_to_bytes(coordinates + 32, y);
    check(hexeq(coordinates, "3d5ada2fcf73b6d79338c5f1fc27e79c67bc44f320e721ffec9d7dcd527c2e2d9"
                              "f965bc6a021fb0c279874d4c42d14a648cc08293065d607712b74be1f36e1d4"), "H2E PWE matches hostap on both coordinates");
    check(sae_send_commit(model_send, &h2e_model, &station) == 0 && h2e_model.auth_tx_status == 126,
          "an H2E commit carries status 126");
    check(sae_commit_check(&authenticator, h2e_model.auth_tx_payload + 2, h2e_model.auth_tx_payload + 34) == 0 &&
          sae_process_commit(&authenticator) == 0, "the H2E peer processes the station's commit");
    struct piano_wifi_8021x_auth commit = {.generation = 22, .transaction = PIANO_WIFI_8021X_AUTH_TX_COMMIT,
                                           .payload_len = PIANO_WIFI_8021X_AUTH_COMMIT_BYTES, .status = 126};
    sae_commit_payload(&authenticator, commit.payload);
    struct piano_wifi_8021x_auth legacy = commit;
    legacy.status = 0;
    check(on_auth_rx(&station, &legacy, model_send, &h2e_model) < 0 && h2e_model.auth_tx == 1,
          "H2E rejects a hunting-and-pecking downgrade");
    check(on_auth_rx(&station, &commit, model_send, &h2e_model) == 0 && h2e_model.auth_tx_status == 0 &&
          sae_check_confirm(&authenticator, h2e_model.auth_tx_payload) == 0, "the H2E confirm retains status zero");
    struct piano_wifi_8021x_auth confirm_wire = {.generation = 22, .transaction = PIANO_WIFI_8021X_AUTH_TX_CONFIRM,
                                                 .payload_len = PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES};
    check(sae_write_confirm(&authenticator, confirm_wire.payload) == 0 &&
          on_auth_rx(&station, &confirm_wire, model_send, &h2e_model) == 0 &&
          !memcmp(station.sae.pmk, authenticator.pmk, sizeof authenticator.pmk), "H2E peers verify and share a PMK");
    const uint8_t ap_elements[] = {48, 2, 1, 0, 244, 1, 0x20};
    const uint8_t gtk_kde[] = {0xdd, 22, 0, 15, 172, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t key_data[sizeof ap_elements + sizeof gtk_kde], gtk[32], index;
    size_t gtk_len;
    memcpy(key_data, ap_elements, sizeof ap_elements);
    memcpy(key_data + sizeof ap_elements, gtk_kde, sizeof gtk_kde);
    check(rsnxe_h2e(ap_elements, sizeof ap_elements) &&
          parse_key_data(key_data, sizeof key_data, ap_elements, sizeof ap_elements, true,
                         gtk, &gtk_len, &index, NULL, NULL, NULL, NULL) == 0, "H2E validates the RSNE and RSNXE in message 3");
    key_data[6] ^= 0x20;
    check(parse_key_data(key_data, sizeof key_data, ap_elements, sizeof ap_elements, true,
                         gtk, &gtk_len, &index, NULL, NULL, NULL, NULL) == -2, "message 3 rejects a changed RSNXE");
    check(parse_key_data(key_data, 4, ap_elements, sizeof ap_elements, true,
                         gtk, &gtk_len, &index, NULL, NULL, NULL, NULL) == -2, "message 3 rejects a missing RSNXE");
    sae_clear(&station.sae);
    sae_clear(&authenticator);
  }

  // The AKM 8 four-way: the golden PTK first (KDF-384 over fixed nonces), then the exchange against the model
  // authenticator, whose message 3 carries the RSN, the GTK KDE and the IGTK KDE.
  uint8_t pmk8[32];
  static const char pmk8_hex[] = "1d9e5b1512ab5e170f20bf9e33d125c60add4df978c1a7636385f2eb44780eed";
  for (size_t i = 0; i < 32; i++) { unsigned v; sscanf(&pmk8_hex[2 * i], "%2x", &v); pmk8[i] = (uint8_t)v; }
  struct handshake p8 = {0};
  p8.akm = 8;
  memcpy(p8.aa, ap_mac, 6);
  memcpy(p8.spa, sta_mac, 6);
  for (int i = 0; i < 32; i++) { p8.anonce[i] = (uint8_t)(i + 1); p8.snonce[i] = (uint8_t)(i + 33); }
  derive_ptk(pmk8, &p8);
  check(hexeq(p8.ptk, "18f6c5ea5a5c33aff49cc492625709b0a1f238e4985c1f905b928d9ae80d2413"
                      "ad3b7f7df0685aa83885ccf3806d5521"), "the AKM 8 PTK (KDF-384, 802.11-2020 framing): the golden vector");
  {
    struct handshake psk = p8;
    psk.akm = 6;
    psk.key_ver = descriptor_version(psk.akm);
    derive_ptk(pmk8, &psk);
    check(!memcmp(psk.ptk, p8.ptk, sizeof p8.ptk), "PSK-SHA256 and SAE use the same PTK KDF");
    uint8_t first[K_DATA];
    const uint8_t counter[8] = {0, 0, 0, 0, 0, 0, 0, 1};
    struct model psk_model = {0};
    size_t bytes = build_key(first, 3, KI_PAIRWISE | KI_ACK, counter, psk.anonce, NULL, 0, pmk8, true);
    check(on_eapol(pmk8, &psk, first, bytes, model_send, &psk_model) == 0 && psk_model.eapol_tx == 1 &&
          (be16(psk_model.last + K_INFO) & KI_VERSION) == 3,
          "PSK-SHA256 answers descriptor 3 using the configured PMK");
    derive_ptk(pmk8, &psk);
    check(mic_of(psk.ptk, psk_model.last, psk_model.last_len, mic, true) &&
          !memcmp(mic, psk_model.last + K_MIC, 16), "PSK-SHA256 message 2 uses AES-CMAC");
  }
  struct model m8 = {0};
  memcpy(m8.pmk, pmk8, 32);
  memcpy(m8.aa, ap_mac, 6);
  memcpy(m8.spa, sta_mac, 6);
  arc4random_buf(m8.anonce, 32);
  arc4random_buf(m8.gtk, 16);
  uint8_t gtki[16];
  arc4random_buf(gtki, 16);
  struct handshake h8 = {0};
  h8.generation = 9;
  memcpy(h8.aa, ap_mac, 6);
  memcpy(h8.spa, sta_mac, 6);
  h8.akm = 8;
  h8.key_ver = 0;
  h8.sae_verified = true;
  memcpy(h8.sae.pmk, pmk8, sizeof pmk8);
  const uint8_t rsn8[] = {48, 14, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0x00, 0xc0};
  memcpy(h8.ap_rsn, rsn8, sizeof rsn8); h8.ap_rsn_len = sizeof rsn8;
  memcpy(h8.own_rsn, rsn8, sizeof rsn8); h8.own_rsn_len = sizeof rsn8;
  h8.pairwise = 4; h8.group = 4;
  replay[7] = 1;
  n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK, replay, m8.anonce, NULL, 0, zero16, 1);
  check(on_eapol(pmk8, &h8, f, n, model_send, &m8) == 0 && m8.eapol_tx == 1 && h8.state == 1,
        "an SAE association's message 1 answered with message 2");
  struct handshake a8 = h8;
  memcpy(a8.snonce, m8.last + K_NONCE, 32);
  memcpy(a8.anonce, m8.anonce, 32);
  derive_ptk(pmk8, &a8);
  mic_of(a8.ptk, m8.last, m8.last_len, mic, 1);
  check(!memcmp(mic, m8.last + K_MIC, 16) && be16(m8.last + K_INFO) == (0 | KI_PAIRWISE | KI_MIC),
        "message 2's AES-CMAC verifies at the authenticator, descriptor version 0");
  check(be16(m8.last + K_DATALEN) == sizeof rsn8 && !memcmp(m8.last + K_DATA, rsn8, sizeof rsn8),
        "message 2 carries the PMF RSN element");
  uint8_t kd8[128];
  size_t kl8 = 0;
  memcpy(kd8, rsn8, sizeof rsn8); kl8 = sizeof rsn8;
  kd8[kl8++] = 0xdd; kd8[kl8++] = 22; kd8[kl8++] = 0x00; kd8[kl8++] = 0x0f; kd8[kl8++] = 0xac; kd8[kl8++] = 1;
  kd8[kl8++] = 1; kd8[kl8++] = 0;
  memcpy(kd8 + kl8, m8.gtk, 16); kl8 += 16;
  static const uint8_t ipn[6] = {1, 2, 3, 4, 5, 6};
  kd8[kl8++] = 0xdd; kd8[kl8++] = 28; kd8[kl8++] = 0x00; kd8[kl8++] = 0x0f; kd8[kl8++] = 0xac; kd8[kl8++] = 9;
  kd8[kl8++] = 0x04; kd8[kl8++] = 0x00;               // the IGTK KDE: key id 4 (little endian), the IPN, then the key
  memcpy(kd8 + kl8, ipn, 6); kl8 += 6;
  memcpy(kd8 + kl8, gtki, 16); kl8 += 16;
  kd8[kl8++] = 0xdd;
  while (kl8 % 8) kd8[kl8++] = 0;
  uint8_t wk8[160];
  size_t wkl8 = sizeof wk8;
  check(aes_wrap(a8.ptk + 16, 16, kd8, kl8, wk8, &wkl8) == 0, "the model wraps message 3's key data (GTK and IGTK)");
  replay[7] = 2;
  n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk8, (uint16_t)wkl8, a8.ptk, 1);
  f[K_RSC] = 5;
  mic_of(a8.ptk, f, n, f + K_MIC, 1);
  r3 = on_eapol(pmk8, &h8, f, n, model_send, &m8);
  check(r3 == 1 && h8.state == 2 && m8.eapol_tx == 2, "message 3 checked and answered with message 4");
  check(m8.keys == 3 && !memcmp(m8.tk, a8.ptk + 32, 16) && !memcmp(m8.gtk_got, m8.gtk, 16) && m8.key_group_index == 1 &&
        m8.igtk_keys == 1 && m8.igtk_key_index == 4 && m8.igtk_rsc == 0x060504030201ull && !memcmp(m8.igtk_got, gtki, 16),
        "three keys handed over: the pairwise, the group (index 1) and the IGTK (cipher 7, LE16 id 4, IPN as RSC)");
  // A retransmitted message 3 (a higher replay counter, the same IGTK) must not reinstall the key: the kext's BIP
  // replay state (the IPN it holds) would be reset, reopening BIP replay. The pairwise and group keys go again.
  replay[7] = 3;
  n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk8, (uint16_t)wkl8, a8.ptk, 1);
  int igtk_before = m8.igtk_keys, keys_before = m8.keys;
  check(on_eapol(pmk8, &h8, f, n, model_send, &m8) == 1 && m8.igtk_keys == igtk_before && m8.keys == keys_before + 2,
        "a retransmitted message 3 does not reinstall the identical IGTK (the other keys go)");
  // Message 3 without an IGTK KDE fails closed for AKM 8: the handshake is refused.
  {
    struct handshake h8c = h8;
    h8c.state = 1;
    h8c.replay_seen = false;
    uint8_t kd_noigtk[64];
    size_t kln = 0;
    memcpy(kd_noigtk, rsn8, sizeof rsn8); kln = sizeof rsn8;
    kd_noigtk[kln++] = 0xdd; kd_noigtk[kln++] = 22; kd_noigtk[kln++] = 0x00; kd_noigtk[kln++] = 0x0f; kd_noigtk[kln++] = 0xac;
    kd_noigtk[kln++] = 1; kd_noigtk[kln++] = 1; kd_noigtk[kln++] = 0;
    memcpy(kd_noigtk + kln, m8.gtk, 16); kln += 16;
    kd_noigtk[kln++] = 0xdd;
    while (kln % 8) kd_noigtk[kln++] = 0;
    uint8_t wkn[96];
    size_t wkln = sizeof wkn;
    aes_wrap(a8.ptk + 16, 16, kd_noigtk, kln, wkn, &wkln);
    replay[7] = 5;
    n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wkn, (uint16_t)wkln, a8.ptk, 1);
    check(on_eapol(pmk8, &h8c, f, n, model_send, &m8) < 0, "an AKM 8 message 3 with no IGTK KDE is refused (PMF fails closed)");
    // A message 3 whose IGTK key id is out of range (wire bytes 06 00, or the big-endian 00 04) is refused.
    uint8_t kd_badid[128];
    size_t klb = 0;
    memcpy(kd_badid, rsn8, sizeof rsn8); klb = sizeof rsn8;
    kd_badid[klb++] = 0xdd; kd_badid[klb++] = 22; kd_badid[klb++] = 0x00; kd_badid[klb++] = 0x0f; kd_badid[klb++] = 0xac;
    kd_badid[klb++] = 1; kd_badid[klb++] = 1; kd_badid[klb++] = 0;
    memcpy(kd_badid + klb, m8.gtk, 16); klb += 16;
    kd_badid[klb++] = 0xdd; kd_badid[klb++] = 28; kd_badid[klb++] = 0x00; kd_badid[klb++] = 0x0f; kd_badid[klb++] = 0xac;
    kd_badid[klb++] = 9;
    size_t kid_at = klb;
    kd_badid[klb++] = 0x06; kd_badid[klb++] = 0x00;   // key id 6: out of range
    memcpy(kd_badid + klb, ipn, 6); klb += 6;
    memcpy(kd_badid + klb, gtki, 16); klb += 16;
    kd_badid[klb++] = 0xdd;
    while (klb % 8) kd_badid[klb++] = 0;
    uint8_t wkb[160];
    size_t wklb = sizeof wkb;
    aes_wrap(a8.ptk + 16, 16, kd_badid, klb, wkb, &wklb);
    replay[7] = 6;
    n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wkb, (uint16_t)wklb, a8.ptk, 1);
    check(on_eapol(pmk8, &h8c, f, n, model_send, &m8) < 0, "an AKM 8 message 3 with an out-of-range IGTK key id is refused");
    kd_badid[kid_at] = 0x00; kd_badid[kid_at + 1] = 0x04;   // the big-endian spelling of 4: not a legal wire encoding
    wklb = sizeof wkb;
    aes_wrap(a8.ptk + 16, 16, kd_badid, klb, wkb, &wklb);
    replay[7] = 8;
    n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wkb, (uint16_t)wklb, a8.ptk, 1);
    check(on_eapol(pmk8, &h8c, f, n, model_send, &m8) < 0, "an AKM 8 message 3 with a big-endian IGTK key id is refused");
  }
  // A failed IGTK install (the kext refuses the cipher 7 key) must not authorize the link.
  {
    struct handshake h8d = h8;
    h8d.state = 1;
    h8d.replay_seen = false;
    h8d.igtk_have = false;
    m8.fail_igtk = 1;
    int keys_before2 = m8.keys;
    replay[7] = 7;
    n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk8, (uint16_t)wkl8, a8.ptk, 1);
    check(on_eapol(pmk8, &h8d, f, n, model_send, &m8) == -1 && m8.keys == keys_before2 + 2,
          "a failed IGTK install propagates: the link is not authorized");
    m8.fail_igtk = 0;
  }
  mic_of(a8.ptk, m8.last, m8.last_len, mic, 1);
  check(!memcmp(mic, m8.last + K_MIC, 16) && be16(m8.last + K_INFO) == (0 | KI_PAIRWISE | KI_MIC | KI_SECURE),
        "message 4's MIC verifies");
  // A group rekey under AKM 8 carries a new GTK and a new IGTK.
  uint8_t gtk2_8[16], gtki2[16];
  arc4random_buf(gtk2_8, 16);
  arc4random_buf(gtki2, 16);
  kl8 = 0;
  kd8[kl8++] = 0xdd; kd8[kl8++] = 22; kd8[kl8++] = 0x00; kd8[kl8++] = 0x0f; kd8[kl8++] = 0xac; kd8[kl8++] = 1;
  kd8[kl8++] = 2; kd8[kl8++] = 0;
  memcpy(kd8 + kl8, gtk2_8, 16); kl8 += 16;
  kd8[kl8++] = 0xdd; kd8[kl8++] = 28; kd8[kl8++] = 0x00; kd8[kl8++] = 0x0f; kd8[kl8++] = 0xac; kd8[kl8++] = 9;
  kd8[kl8++] = 0x05; kd8[kl8++] = 0x00;
  static const uint8_t ipn2[6] = {9, 8, 7, 6, 5, 4};
  memcpy(kd8 + kl8, ipn2, 6); kl8 += 6;
  memcpy(kd8 + kl8, gtki2, 16); kl8 += 16;
  kd8[kl8++] = 0xdd;
  while (kl8 % 8) kd8[kl8++] = 0;
  wkl8 = sizeof wk8;
  aes_wrap(a8.ptk + 16, 16, kd8, kl8, wk8, &wkl8);
  replay[7] = 4;
  n = build_key(f, 0, 2 | KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED, replay, NULL, wk8, (uint16_t)wkl8, a8.ptk, 1);
  check(on_eapol(pmk8, &h8, f, n, model_send, &m8) == 0 && !memcmp(m8.gtk_got, gtk2_8, 16) && m8.key_group_index == 2 &&
        m8.igtk_keys == 2 && m8.igtk_key_index == 5 && m8.igtk_rsc == 0x040506070809ull && !memcmp(m8.igtk_got, gtki2, 16),
        "an AKM 8 group rekey installs the new GTK (index 2) and IGTK (LE16 id 5, its IPN)");
  // A retransmitted group message 1 (a higher replay counter, the same IGTK) is answered but does not reinstall it.
  replay[7] = 5;
  n = build_key(f, 0, 2 | KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED, replay, NULL, wk8, (uint16_t)wkl8, a8.ptk, 1);
  igtk_before = m8.igtk_keys;
  check(on_eapol(pmk8, &h8, f, n, model_send, &m8) == 0 && m8.igtk_keys == igtk_before,
        "a retransmitted group message 1 does not reinstall the identical IGTK");
  // A wrong-MIC message 3 under AKM 8 is ignored.
  struct handshake h8b = h8;
  h8b.state = 1;
  h8b.replay_seen = false;
  h8b.bad_mic = 0;
  replay[7] = 9;
  n = build_key(f, 0, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk8, (uint16_t)wkl8, a8.ptk, 1);
  f[K_MIC] ^= 1;
  check(on_eapol(pmk8, &h8b, f, n, model_send, &m8) == 0 && h8b.state == 1, "an AKM 8 message 3 with a wrong MIC is ignored");
  printf("%s: %d failure(s)\n", gFails ? "FAIL" : "PASS", gFails);
  return gFails ? 1 : 0;
}

int main(int argc, char **argv)
{
  const char *profile = DEFAULT_PROFILE;
  bool once = false;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--self-test")) return self_test();
    if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
    else if (!strcmp(argv[i], "--once")) once = true;
    else { fprintf(stderr, "usage: piano-wifi-supplicant [--profile FILE] [--once] | --self-test\n"); return 64; }
  }
  if (geteuid() != 0) { fprintf(stderr, "piano-wifi-supplicant: run as root\n"); return 1; }
  openlog("piano-wifi-supplicant", LOG_PID, LOG_DAEMON);
  gSyslog = true;
  return run(profile, once);
}
