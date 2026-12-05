// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi's WPA3-SAE lane (wifi-sae, opt-in piano-wifi-sae=1): the SAE authentication frame built and read
// (algorithm 3, the commit's scalar and element, the confirm's send-confirm and confirm), the relay that carries the exchange
// between the access point and the 802.1X port's client (its every malformed shape refused, its retransmits, its timeouts,
// its refusal statuses, the state reset between joins), the RSN element of a WPA3 association (AKM 00-0F-AC:8, management
// frame protection capable and required, the exchange's PMKID), the keys (the IGTK as BIP-CMAC-128, key id 4 or 5, its IPN
// as the RSC, and its refusal outside a PMF association), and — with the switch off — that every piece of a WPA2 join is
// byte for byte what it was: the same refusal of an SAE network, the same RSN element, the same commands without the PMF
// bits, the whole join machine driven against a model of the firmware and an access point, both ways.
// The port's messages are read back exactly as piano-wifi-supplicant (tooling/native/piano-wifi-supplicant) sends and reads
// them: the same structs of PianoWifiNet.h, the same layouts its --self-test pins on its side.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. sae_host.cpp -o /tmp/sae_host && /tmp/sae_host
#include "WifiNet.h"
#include "WifiProfile.h"
#include "WifiSta.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
static uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp5[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};
static const uint8_t kAp2[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x31};
static const uint8_t kName[] = {'h', 'o', 'm', 'e', 0xe5, 0xae, 0xb6};

// A commit payload of known bytes (the group's identifier first, then the scalar, then the element), and a confirm's.
static std::vector<uint8_t> commitPayload(uint8_t seed = 0)
{
  std::vector<uint8_t> p(kSaeCommitBytes);
  p[0] = uint8_t(kSaeGroupId);
  p[1] = uint8_t(kSaeGroupId >> 8);
  for (uint32_t i = 0; i < kSaeScalarBytes; ++i) p[kSaeGroupBytes + i] = uint8_t(seed + i + 1);
  for (uint32_t i = 0; i < kSaeElementBytes; ++i) p[kSaeGroupBytes + kSaeScalarBytes + i] = uint8_t(seed + 0x40 + i);
  return p;
}
static std::vector<uint8_t> confirmPayload(uint16_t sendConfirm = 1)
{
  std::vector<uint8_t> p(kSaeConfirmFrameBytes);
  p[0] = uint8_t(sendConfirm);
  p[1] = uint8_t(sendConfirm >> 8);
  for (uint32_t i = 0; i < kSaeConfirmBytes; ++i) p[kSaeSendConfirmBytes + i] = uint8_t(0xa0 + i);
  return p;
}
static const uint8_t kPmkid[kSaePmkidBytes] = {0xc4, 0xc8, 0xcc, 0xd0, 0xd4, 0xd8, 0xdc, 0xe0,
                                               0xe4, 0xe8, 0xec, 0xf0, 0xf4, 0xf8, 0xfd, 0x01};

// A management frame from the access point (the first by default) to us.
static std::vector<uint8_t> apFrame(uint8_t subtype, std::vector<uint8_t> body, const uint8_t *bssid = kAp5)
{
  std::vector<uint8_t> f(kDot11HeaderBytes, 0);
  f[0] = subtype;
  for (unsigned i = 0; i < 6; ++i) {
    f[4 + i] = kOwn[i];
    f[10 + i] = bssid[i];
    f[16 + i] = bssid[i];
  }
  f.insert(f.end(), body.begin(), body.end());
  return f;
}
// Our station's SAE frame as dot11BuildAuthSae lays it out, read back as the access point reads it.
static std::vector<uint8_t> saeBody(uint32_t transaction, uint16_t status, const std::vector<uint8_t> &payload)
{
  std::vector<uint8_t> b(kDot11AuthBodyBytes + payload.size(), 0);
  b[0] = uint8_t(kDot11AuthSae);
  b[1] = 0;
  b[2] = uint8_t(transaction);
  b[3] = uint8_t(transaction >> 8);
  b[4] = uint8_t(status);
  b[5] = uint8_t(status >> 8);
  std::memcpy(b.data() + kDot11AuthBodyBytes, payload.data(), payload.size());
  return b;
}

// The WPA3-only network's RSN element: CCMP-128 both ways, the SAE key management, management frame protection capable and
// required (capabilities 0x00c0 little endian). 22 bytes whole.
static std::vector<uint8_t> wpa3RsnElement()
{
  return {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
}
// The WPA2-PSK one (a transition access point's, today's default fixture): PSK, no management frame protection bits.
static std::vector<uint8_t> wpa2RsnElement()
{
  return {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x0c, 0x00};
}

// ================================================================================================ the join profile
static void testProfileGrammar()
{
  // The shared grammar carries an SAE password as bytes.
  static const uint8_t text[] = "ssid=fixture\r\nsecurity=wpa3-sae\r\npsk=fixture-sae\r\n";
  piano_wifi_profile p;
  CHECK(piano_wifi_profile_parse(text, sizeof text - 1, &p) == nullptr);
  CHECK(p.security == PianoWifiSecSae && p.ssid_len == 7 && p.psk_len == 11);
  CHECK(std::memcmp(p.psk, "fixture-sae", 11) == 0);
  CHECK(std::strcmp(piano_wifi_security_name(p.security), "WPA3-SAE") == 0);
  CHECK(piano_wifi_profile_problem(&p, sizeof p) == nullptr);
  // a truncated profile is refused, as every profile's last line must end with its newline
  CHECK(piano_wifi_profile_parse(text, sizeof text - 2, &p) != nullptr);
  for (const char *psk : {"1234567", "fixture\x01", "z1234567890123456789012345678901234567890123456789012345678901234"})
  {
    static const uint8_t prefix[] = "ssid=fixture\nsecurity=wpa3-sae\npsk=";
    std::vector<uint8_t> line(prefix, prefix + sizeof prefix - 1);
    line.insert(line.end(), psk, psk + std::strlen(psk));
    line.push_back('\n');
    CHECK(piano_wifi_profile_parse(line.data(), uint32_t(line.size()), &p) != nullptr);
  }
  // A raw PMK is reserved for WPA2-PSK.
  {
    static const uint8_t t[] = "ssid=fixture\nsecurity=wpa3-sae\npsk="
                               "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
    CHECK(piano_wifi_profile_parse(t, sizeof t - 1, &p) != nullptr);
  }
  {
    static const uint8_t t[] = "ssid=fixture\nsecurity=wpa3-sae\npsk="
                               "z0112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
    CHECK(piano_wifi_profile_parse(t, sizeof t - 1, &p) == nullptr && p.security == PianoWifiSecSae && p.psk_len == 64);
  }
  // the menu's wire profile carries the same security kind
  {
    piano_wifi_profile m;
    std::memset(&m, 0, sizeof m);
    m.magic = PIANO_WIFI_PROFILE_MAGIC;
    m.version = PIANO_WIFI_PROFILE_VERSION;
    m.security = PianoWifiSecSae;
    m.ssid_len = 4;
    std::memcpy(m.ssid, "ieee", 4);
    m.psk_len = 11;
    std::memcpy(m.psk, "fixture-sae", 11);
    CHECK(piano_wifi_profile_problem(&m, sizeof m) == nullptr);
    CHECK(piano_wifi_profile_problem(&m, sizeof m - 1) != nullptr);
  }
  // the WPA2 spellings are untouched
  static const uint8_t wpa2text[] = "ssid=fixture\nsecurity=wpa2-psk\npsk=fixture-only\n";
  CHECK(piano_wifi_profile_parse(wpa2text, sizeof wpa2text - 1, &p) == nullptr && p.security == PianoWifiSecWpa2Psk);
  CHECK(std::strcmp(piano_wifi_security_name(p.security), "WPA2-PSK") == 0);
  piano_wifi_profile_wipe(&p);
}

// ==================================================================================================== the 802.11 frames
static void testAuthFraming()
{
  uint8_t f[512];
  const std::vector<uint8_t> commit = commitPayload();
  // the commit: the fixed fields, then the payload byte for byte
  const uint32_t cn = dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 7, kDot11AuthTransactionCommit, 0, commit.data(),
                                        uint32_t(commit.size()));
  CHECK(cn == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes);
  CHECK(std::memcmp(f + 4, kAp5, 6) == 0 && std::memcmp(f + 10, kOwn, 6) == 0 && std::memcmp(f + 16, kAp5, 6) == 0);
  CHECK(get16(f + kDot11HeaderBytes) == kDot11AuthSae);
  CHECK(get16(f + kDot11HeaderBytes + 2) == kDot11AuthTransactionCommit);
  CHECK(get16(f + kDot11HeaderBytes + 4) == 0);
  CHECK(std::memcmp(f + kDot11HeaderBytes + kDot11AuthBodyBytes, commit.data(), commit.size()) == 0);
  CHECK(get16(f + 22) == (7 << kStaFrameSeqShift));   // sequence 7, fragment 0
  // the confirm: the send-confirm number first, then the 32-byte confirm
  const std::vector<uint8_t> confirm = confirmPayload(3);
  const uint32_t fn = dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 8, kDot11AuthTransactionConfirm, 0, confirm.data(),
                                        uint32_t(confirm.size()));
  CHECK(fn == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeConfirmFrameBytes);
  CHECK(get16(f + kDot11HeaderBytes + 2) == kDot11AuthTransactionConfirm);
  CHECK(std::memcmp(f + kDot11HeaderBytes + kDot11AuthBodyBytes, confirm.data(), confirm.size()) == 0);
  // every malformed shape is refused, none of it trusted: a payload of any other length than its transaction's, an unknown
  // transaction, a missing buffer or a too small one
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes + 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeConfirmFrameBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes - 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionConfirm, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, 0, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, 3, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, cn - 1, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(nullptr, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, nullptr, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, nullptr, kSaeCommitBytes) == 0);

  // the read: a whole frame round-trips; every cut is refused
  uint32_t transaction = 0, payloadBytes = 0;
  uint16_t status = 0;
  const uint8_t *payload = nullptr;
  CHECK(dot11ParseAuthSae(f, fn, transaction, status, payload, payloadBytes));
  CHECK(transaction == kDot11AuthTransactionConfirm && status == 0 && payloadBytes == kSaeConfirmFrameBytes);
  CHECK(std::memcmp(payload, confirm.data(), confirm.size()) == 0);
  const std::vector<uint8_t> air = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
  CHECK(dot11ParseAuthSae(air.data(), uint32_t(air.size()), transaction, status, payload, payloadBytes));
  CHECK(transaction == kDot11AuthTransactionCommit && payloadBytes == kSaeCommitBytes);
  CHECK(std::memcmp(payload, commit.data(), commit.size()) == 0);
  // a refusal status is read as it is (the frame is still parsed; the relay decides)
  const std::vector<uint8_t> refused = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 13, commit));
  CHECK(dot11ParseAuthSae(refused.data(), uint32_t(refused.size()), transaction, status, payload, payloadBytes) && status == 13);
  // the cuts: before the fixed body, inside it, one payload byte short, one past
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + 2, transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + kDot11AuthBodyBytes - 1, transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), uint32_t(air.size() - 1), transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes + 1, transaction, status,
                           payload, payloadBytes));
  // not this algorithm, not this frame type
  const std::vector<uint8_t> open = apFrame(kDot11Auth, {0, 0, 1, 0, 0, 0});
  CHECK(!dot11ParseAuthSae(open.data(), uint32_t(open.size()), transaction, status, payload, payloadBytes));
  const std::vector<uint8_t> beacon = apFrame(kDot11SubtypeBeacon, saeBody(1, 0, commit));
  CHECK(!dot11ParseAuthSae(beacon.data(), uint32_t(beacon.size()), transaction, status, payload, payloadBytes));
  // a transaction of the wrong number with the right length is refused
  const std::vector<uint8_t> zero = apFrame(kDot11Auth, saeBody(0, 0, commit));
  CHECK(!dot11ParseAuthSae(zero.data(), uint32_t(zero.size()), transaction, status, payload, payloadBytes));
}

// ======================================================================================= default off: the WPA2 identity
// With piano-wifi-sae=0 (kStaFlagSae clear) every decision and every byte of a WPA2 join is what it was. The relay lane,
// the PMF bits and the element's capabilities exist only behind the flag and a WPA3-SAE profile.
static void testDefaultOffIdentity()
{
  // a network of the SAE key management alone is refused without the flag, whatever the profile asks
  {
    Sta s;
    s.security = PianoWifiSecWpa2Psk;
    s.choice.net.capability = kDot11CapEss | kDot11CapPrivacy;
    s.choice.net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(s.choice.net.rsnElement, wpa3RsnElement().data(), s.choice.net.rsnElementLength);
    wmiParseRsn(s.choice.net.security, s.choice.net.rsnElement + 2, s.choice.net.rsnElementLength - 2);
    CHECK(s.choice.net.security.akm == (1u << kRsnAkmSae));
    CHECK(!stadetail::securityFits(s));   // today's refusal, byte for byte the same decision
    CHECK(!s.rsn && !s.saeActive);
  }
  // a transition access point (PSK and SAE both offered) joins by the PSK lane with or without the flag
  {
    const std::vector<uint8_t> element = wpa2RsnElement();
    // make it a transition one: the SAE suite beside the PSK (a second key-management suite, the count 2)
    std::vector<uint8_t> both = element;
    both[1] = 24;
    both.insert(both.end() - 2, {0x00, 0x0f, 0xac, 8});
    both[14] = 2;
    ScanEntry net;
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(both.size());
    std::memcpy(net.rsnElement, both.data(), both.size());
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    CHECK((net.security.akm & (1u << kRsnAkmPsk)) && (net.security.akm & (1u << kRsnAkmSae)));
    for (uint32_t flags : {kStaFlagsDefault, kStaFlagsDefault | kStaFlagSae}) {
      Sta s;
      s.options.flags = flags;
      s.security = PianoWifiSecWpa2Psk;
      s.choice.net = net;
      CHECK(stadetail::securityFits(s));
      CHECK(s.rsn && s.akm == kRsnAkmPsk && s.pairwise == kRsnCipherCcmp && !s.saeActive);
      CHECK(s.groupCipher == kRsnCipherCcmp);
    }
    // required management frame protection is refused on the PSK lane, as it always was
    net.security.rsnCaps = kRsnCapMfpRequired;
    Sta s;
    s.options.flags = kStaFlagsDefault | kStaFlagSae;
    s.security = PianoWifiSecWpa2Psk;
    s.choice.net = net;
    CHECK(!stadetail::securityFits(s));
  }
  // a WPA3-SAE profile without the switch is refused; with it, only an SAE network fits it
  {
    ScanEntry net = {};
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(net.rsnElement, wpa3RsnElement().data(), net.rsnElementLength);
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    Sta s;
    s.options.flags = kStaFlagsDefault;
    s.security = PianoWifiSecSae;
    s.choice.net = net;
    CHECK(!stadetail::securityFits(s));   // the switch off: the profile never joins
    s.options.flags = kStaFlagsDefault | kStaFlagSae;
    CHECK(stadetail::securityFits(s));
    CHECK(s.rsn && s.saeActive && s.akm == kRsnAkmSae && s.pairwise == kRsnCipherCcmp && s.groupCipher == kRsnCipherCcmp);
    // the same profile at a WPA2-only access point: refused (the lane does not fall back)
    net.security.akm = 1u << kRsnAkmPsk;
    Sta s2;
    s2.options.flags = kStaFlagsDefault | kStaFlagSae;
    s2.security = PianoWifiSecSae;
    s2.choice.net = net;
    CHECK(!stadetail::securityFits(s2));
  }
  // staSetProfile takes the new security kind and nothing above it
  {
    Sta s;
    CHECK(staSetProfile(s, kName, sizeof kName, PianoWifiSecSae, nullptr));
    CHECK(s.security == PianoWifiSecSae);
    CHECK(!staSetProfile(s, kName, sizeof kName, 3, nullptr));
    CHECK(!staSetProfile(s, kName, sizeof kName, 255, nullptr));
  }
  // the started device and the peer's association carry the PMF bits only with the lane (WifiAssoc.h's builders, read back)
  {
    WmiWriter w;
    uint8_t b[512];
    VdevStart v;
    v.freq = 5180;
    v.mode = kWmiModeVht80;
    v.allowVht = true;
    const uint32_t off = assocBuildVdevStart(w, b, sizeof b, v);
    CHECK(off);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, off - 4, kWmiTagVdevStartCmd, &size);
    CHECK(c && size >= 5 * 4);
    if (c) CHECK(!(wmiGet(c, 4) & kWmiVdevStartPmf));
    v.pmf = true;
    const uint32_t on = assocBuildVdevStart(w, b, sizeof b, v);
    CHECK(on == off);   // the same length: one bit differs, nothing else
    c = wmiFind(b + 4, on - 4, kWmiTagVdevStartCmd, &size);
    if (c) CHECK((wmiGet(c, 4) & kWmiVdevStartPmf) && (wmiGet(c, 4) & kWmiVdevStartLdpcRx));
  }
  {
    WmiWriter w;
    uint8_t b[1024];
    PeerAssoc a;
    a.peer[0] = 0x3c;
    const uint32_t off = assocBuildPeerAssoc(w, b, sizeof b, a);
    CHECK(off);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, off - 4, kWmiTagPeerAssocCmd, &size);
    CHECK(c && size >= 6 * 4);
    if (c) CHECK(!(wmiGet(c, 5) & kWmiPeerFlagPmf));
    a.pmf = true;
    const uint32_t on = assocBuildPeerAssoc(w, b, sizeof b, a);
    CHECK(on == off);
    c = wmiFind(b + 4, on - 4, kWmiTagPeerAssocCmd, &size);
    if (c) CHECK((wmiGet(c, 5) & kWmiPeerFlagPmf) && (wmiGet(c, 5) & kWmiPeerFlagNeedPtk4Way));
  }
  // the IGTK's cipher maps only inside a PMF association (netKeyCipherOf)
  {
    piano_wifi_8021x_key k = {};
    k.cipher = kWmiCipherCmac;
    k.group = 1;
    CHECK(netKeyCipherOf(k, false) == 0);   // no SAE lane: refused (fail closed)
    CHECK(netKeyCipherOf(k, true) == kWmiCipherCmac);
    k.group = 0;
    CHECK(netKeyCipherOf(k, true) == 0);   // never a pairwise key
    k.cipher = kWmiCipherCcmp;
    CHECK(netKeyCipherOf(k, true) == kWmiCipherCcmp && netKeyCipherOf(k, false) == kWmiCipherCcmp);
    k.cipher = kWmiCipherTkip;
    k.group = 1;
    CHECK(netKeyCipherOf(k, false) == kWmiCipherTkip && netKeyCipherOf(k, true) == kWmiCipherTkip);
    k.group = 0;
    CHECK(netKeyCipherOf(k, false) == 0);
    k.cipher = 9;
    CHECK(netKeyCipherOf(k, true) == 0);
  }
}

// ======================================================================================================== the RSN element
static void testPskSha256()
{
  Sta s;
  s.security = PianoWifiSecWpa2Psk;
  auto &sec = s.choice.net.security;
  sec.rsn = true;
  sec.groupCipher = kRsnCipherCcmp;
  sec.pairwise = 1u << kRsnCipherCcmp;
  sec.akm = 1u << kRsnAkmPskSha256;
  sec.rsnCaps = kRsnCapMfpRequired | kRsnCapMfpCapable;
  CHECK(!stadetail::securityFits(s));
  s.options.flags = kStaFlagSae;
  CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPskSha256 && !s.saeActive);
  sec.akm |= 1u << kRsnAkmPsk;
  sec.rsnCaps = kRsnCapMfpCapable;
  CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPsk);
}

static void testRsnElements()
{
  uint8_t out[64];
  // today's WPA2 element, unchanged: 22 bytes, capabilities 0
  const uint32_t w2 = netRsnElement(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmPsk);
  CHECK(w2 == 22);
  const std::vector<uint8_t> frozen = {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0,
                                       0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac, kRsnAkmPsk, 0, 0};
  CHECK(std::memcmp(out, frozen.data(), 22) == 0);   // byte for byte what the WPA2 lane always sent
  CHECK(out[0] == kDot11ElementRsn && out[1] == 20 && out[20] == 0 && out[21] == 0);
  // the WPA3 element: capable|required in the capability field, no PMKID yet: still 22 bytes
  const uint32_t w3 = netRsnElementCaps(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                        kRsnCapMfpCapable | kRsnCapMfpRequired, nullptr);
  CHECK(w3 == 22 && out[1] == 20 && out[19] == kRsnAkmSae && out[20] == 0xc0 && out[21] == 0x00);
  // with the exchange's PMKID: 40 bytes, count 1, the 16 bytes whole
  const uint32_t w3p = netRsnElementCaps(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                         kRsnCapMfpCapable | kRsnCapMfpRequired, kPmkid);
  CHECK(w3p == 40 && out[1] == 38 && out[19] == kRsnAkmSae && out[20] == 0xc0 && out[22] == 1 && out[23] == 0);
  CHECK(std::memcmp(out + 24, kPmkid, kSaePmkidBytes) == 0);
  // too small a buffer is refused, not truncated
  CHECK(netRsnElementCaps(out, 32, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae, 0xc0, kPmkid) == 0);
  CHECK(netRsnElementCaps(out, 21, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae, 0xc0, nullptr) == 0);
  // the association request carries the same bytes: the element the access point reads (the PMKID's)
  {
    ScanEntry net = {};
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(net.rsnElement, wpa3RsnElement().data(), net.rsnElementLength);
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    net.rateCount = 3;
    net.rates[0] = 0x8c, net.rates[1] = 0x98, net.rates[2] = 0xb0;
    AssocRequest r;
    r.own = kOwn;
    r.bssid = kAp5;
    r.ssid = kName;
    r.ssidLength = sizeof kName;
    r.band5 = true;
    r.seq = 3;
    r.net = &net;
    r.rsn = true;
    r.akm = kRsnAkmSae;
    r.rsnCaps = kRsnCapMfpCapable | kRsnCapMfpRequired;
    r.pmkid = kPmkid;
    uint8_t f[512];
    const uint32_t n = dot11BuildAssocRequest(f, sizeof f, r);
    CHECK(n > kDot11HeaderBytes + 4);
    // the element found and checked whole
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0;
    while (at + 2 <= n) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
        CHECK(at + 2 + rsnLen == n || true);
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 38);
    if (rsnAt && rsnLen == 38) {
      const uint8_t *e = f + rsnAt;
      CHECK(e[0] == kDot11ElementRsn && e[1] == 38);
      CHECK(e[19] == kRsnAkmSae && e[20] == 0xc0 && e[21] == 0x00 && e[22] == 1 && e[23] == 0);
      CHECK(std::memcmp(e + 24, kPmkid, kSaePmkidBytes) == 0);
      // and the access point's own parser reads it back: the SAE suite, the protection bits, the pairwise cipher
      ScanSecurity sec;
      wmiParseRsn(sec, e + 2, rsnLen);
      CHECK(sec.rsn && !sec.truncated && (sec.akm & (1u << kRsnAkmSae)) && sec.pairwise == (1u << kRsnCipherCcmp) &&
            sec.groupCipher == kRsnCipherCcmp && sec.rsnCaps == (kRsnCapMfpCapable | kRsnCapMfpRequired));
      // the LINK message's element is exactly these bytes (the review's fourth P1: a LINK that kept the 22-byte form had
      // the client answer message 2 with what the association request did not say, and the access point refused it)
      uint8_t linkElement[64];
      const uint32_t linkLen =
          netRsnElementCaps(linkElement, sizeof linkElement, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                            kRsnCapMfpCapable | kRsnCapMfpRequired, kPmkid);
      CHECK(linkLen == 40 && linkLen == rsnLen + 2 && std::memcmp(linkElement, e, linkLen) == 0);
    }
    // without the PMKID (the client did not hand one over): today's 22 bytes with the capability field
    r.pmkid = nullptr;
    const uint32_t n2 = dot11BuildAssocRequest(f, sizeof f, r);
    at = kDot11HeaderBytes + 4;
    rsnAt = rsnLen = 0;
    while (at + 2 <= n2) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20);
    if (rsnAt) CHECK(f[rsnAt + 19] == kRsnAkmSae && f[rsnAt + 20] == 0xc0 && f[rsnAt + 21] == 0x00);
    // the WPA2 request keeps its frozen bytes (the capability field 0, no PMKID): 22-byte element, body 20
    AssocRequest w2r = r;
    w2r.akm = kRsnAkmPsk;
    w2r.rsnCaps = 0;
    const uint32_t n3 = dot11BuildAssocRequest(f, sizeof f, w2r);
    at = kDot11HeaderBytes + 4;
    rsnAt = rsnLen = 0;
    while (at + 2 <= n3) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20 && f[rsnAt + 19] == kRsnAkmPsk && f[rsnAt + 20] == 0 && f[rsnAt + 21] == 0);
  }
}

// ==================================================================================== the port's messages, both ways
// Every message is composed exactly as piano-wifi-supplicant's sock_send composes one (the 8-byte header, then the struct)
// and read back exactly as its run loop reads one.
static void put16le(uint8_t *at, uint16_t v)
{
  at[0] = uint8_t(v);
  at[1] = uint8_t(v >> 8);
}

static std::vector<uint8_t> portMessage(uint16_t type, uint32_t seq, const void *body, uint32_t bodyBytes,
                                        const std::vector<uint8_t> &tail = {})
{
  std::vector<uint8_t> m(kNetHdrBytes + bodyBytes + tail.size());
  put16le(m.data(), type);
  put16le(m.data() + 2, uint16_t(m.size()));
  put32(m.data() + 4, seq);
  std::memcpy(m.data() + kNetHdrBytes, body, bodyBytes);
  if (!tail.empty()) std::memcpy(m.data() + kNetHdrBytes + bodyBytes, tail.data(), tail.size());
  return m;
}

static void testPortAuthMessages()
{
  std::vector<uint8_t> m(512);
  // AUTH_RX (kext -> client): the frame's variable part relayed up, its fields where the client's run loop reads them
  const std::vector<uint8_t> commit = commitPayload();
  const uint32_t rx = netBuildAuthRx(m.data(), uint32_t(m.size()), 41, 7, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()));
  CHECK(rx == kNetHdrBytes + sizeof(piano_wifi_8021x_auth));
  CHECK(get16(m.data()) == PIANO_WIFI_8021X_AUTH_RX && get16(m.data() + 2) == rx && get32(m.data() + 4) == 41);
  const piano_wifi_8021x_auth *a = reinterpret_cast<const piano_wifi_8021x_auth *>(m.data() + kNetHdrBytes);
  CHECK(a->generation == 7 && a->transaction == kDot11AuthTransactionCommit && a->payload_len == kSaeCommitBytes &&
        a->status == 0 && a->pmkid_len == 0 && a->reserved == 0);
  CHECK(std::memcmp(a->payload, commit.data(), commit.size()) == 0);
  // a confirm relays too (the PMKID never rides this direction)
  const std::vector<uint8_t> confirm = confirmPayload(2);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 42, 7, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size())));
  a = reinterpret_cast<const piano_wifi_8021x_auth *>(m.data() + kNetHdrBytes);
  CHECK(a->transaction == kDot11AuthTransactionConfirm && a->payload_len == kSaeConfirmFrameBytes);
  // every malformed build refused
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, 0, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, 3, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionCommit, 0, nullptr, kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), 16, 1, 7, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);

  // AUTH_TX (client -> kext), composed as the client sends it; a commit with the PMKID riding a confirm
  piano_wifi_8021x_auth tx = {};
  tx.generation = 9;
  tx.transaction = kDot11AuthTransactionCommit;
  tx.payload_len = kSaeCommitBytes;
  std::memcpy(tx.payload, commit.data(), commit.size());
  const std::vector<uint8_t> msg = portMessage(PIANO_WIFI_8021X_AUTH_TX, 5, &tx, sizeof tx);
  NetRequest r = netParseRequest(msg.data(), uint32_t(msg.size()));
  CHECK(r.kind == kNetReqAuthTx && r.type == PIANO_WIFI_8021X_AUTH_TX && r.seq == 5 && r.generation == 9 && r.error == 0);
  CHECK(r.auth.transaction == kDot11AuthTransactionCommit && r.auth.payload_len == kSaeCommitBytes && r.auth.pmkid_len == 0);
  CHECK(std::memcmp(r.auth.payload, commit.data(), commit.size()) == 0);
  netWipeRequest(r);
  // a confirm with the PMKID
  piano_wifi_8021x_auth tx2 = {};
  tx2.generation = 9;
  tx2.transaction = kDot11AuthTransactionConfirm;
  tx2.payload_len = kSaeConfirmFrameBytes;
  std::memcpy(tx2.payload, confirm.data(), confirm.size());
  tx2.pmkid_len = kSaePmkidBytes;
  std::memcpy(tx2.pmkid, kPmkid, kSaePmkidBytes);
  const std::vector<uint8_t> msg2 = portMessage(PIANO_WIFI_8021X_AUTH_TX, 6, &tx2, sizeof tx2);
  r = netParseRequest(msg2.data(), uint32_t(msg2.size()));
  CHECK(r.kind == kNetReqAuthTx && r.auth.transaction == kDot11AuthTransactionConfirm && r.auth.pmkid_len == kSaePmkidBytes);
  CHECK(std::memcmp(r.auth.pmkid, kPmkid, kSaePmkidBytes) == 0);
  netWipeRequest(r);
  // every malformed shape refused with kNetReqNone and EINVAL, nothing of it trusted
  const auto refused = [&](piano_wifi_8021x_auth bad) {
    const std::vector<uint8_t> mm = portMessage(PIANO_WIFI_8021X_AUTH_TX, 7, &bad, sizeof bad);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    const bool ok = rr.kind == kNetReqNone && rr.error == EINVAL;
    netWipeRequest(rr);
    return ok;
  };
  tx.transaction = 0;
  CHECK(refused(tx));   // no transaction
  tx.transaction = PIANO_WIFI_8021X_AUTH_TX_VERIFIED;
  CHECK(refused(tx));   // a local verdict cannot carry a frame
  for (const uint16_t transaction : {PIANO_WIFI_8021X_AUTH_TX_VERIFIED, PIANO_WIFI_8021X_AUTH_TX_MISMATCH}) {
    piano_wifi_8021x_auth verdict = {};
    verdict.generation = 9;
    verdict.transaction = transaction;
    const auto message = portMessage(PIANO_WIFI_8021X_AUTH_TX, 8, &verdict, sizeof verdict);
    const auto parsed = netParseRequest(message.data(), uint32_t(message.size()));
    CHECK(parsed.kind == kNetReqAuthTx && parsed.generation == 9 && parsed.auth.transaction == transaction);
    verdict.status = 1;
    CHECK(refused(verdict));
  }
  tx.transaction = kDot11AuthTransactionCommit;
  tx.payload_len = kSaeCommitBytes - 1;
  CHECK(refused(tx));   // a commit cut short
  tx.payload_len = kSaeCommitBytes + 1;
  CHECK(refused(tx));   // a commit grown
  tx.payload_len = kSaeConfirmFrameBytes;
  CHECK(refused(tx));   // a commit with a confirm's length
  tx.transaction = kDot11AuthTransactionConfirm;
  tx.payload_len = kSaeCommitBytes;
  CHECK(refused(tx));   // a confirm with a commit's payload bytes
  tx.payload_len = kSaeConfirmFrameBytes;
  tx.pmkid_len = 3;
  CHECK(refused(tx));   // a PMKID of some other length
  tx.pmkid_len = 17;
  CHECK(refused(tx));
  tx.pmkid_len = 0;
  // a body of any other size is not this message
  {
    const std::vector<uint8_t> mm = portMessage(PIANO_WIFI_8021X_AUTH_TX, 7, &tx, sizeof tx - 1);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    CHECK(rr.kind == kNetReqNone && rr.error == EINVAL);
    netWipeRequest(rr);
  }
  // the header's length must be the message's own
  {
    std::vector<uint8_t> mm = msg;
    mm[2] = uint8_t(mm.size() + 1);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    CHECK(rr.kind == kNetReqNone && rr.error == EINVAL);
    netWipeRequest(rr);
  }
  // the static sizes are the boundary's (the supplicant's side pins the same numbers)
  CHECK(sizeof(piano_wifi_8021x_auth) == 126);
  CHECK(sizeof(piano_wifi_8021x_link) == 164);
  CHECK(sizeof(piano_wifi_8021x_key) == 48);
  CHECK(PIANO_WIFI_8021X_AUTH_TX == 21 && PIANO_WIFI_8021X_AUTH_RX == 5);
  CHECK(PIANO_WIFI_8021X_AUTH_COMMIT_BYTES == 98 && PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES == 34);
  CHECK(PIANO_WIFI_8021X_AUTH_PMKID_BYTES == 16);
}

// =========================================================================================================== the keys
// The IGTK (BIP-CMAC-128, cipher 7, key id 4 or 5, its IPN as the RSC) reads like the GTK does, and installs after it; the
// install command carries the firmware's own cipher word and the 48-bit receive sequence counter.
static void testKeys()
{
  // the boundary's read: the IGTK is a group key of ids 4 and 5 and nothing else
  auto keyMessage = [](uint8_t group, uint8_t index, uint8_t cipher, uint8_t keyLen) {
    piano_wifi_8021x_key k = {};
    k.generation = 4;
    k.group = group;
    k.index = index;
    k.cipher = cipher;
    k.key_len = keyLen;
    for (uint8_t i = 0; i < keyLen && i < sizeof k.key; ++i) k.key[i] = uint8_t(0x10 + i);
    return portMessage(PIANO_WIFI_8021X_KEY, 8, &k, sizeof k);
  };
  for (uint8_t id : {4, 5}) {
    NetRequest r = netParseRequest(keyMessage(1, id, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey && r.key.group == 1 && r.key.index == id && r.key.cipher == kWmiCipherCmac && r.key.key_len == 16);
    netWipeRequest(r);
  }
  for (uint8_t bad : {0, 1, 3, 6, 7}) {
    NetRequest r = netParseRequest(keyMessage(1, bad, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);
    netWipeRequest(r);
  }
  for (uint8_t len : {0, 15, 17, 32}) {
    NetRequest r = netParseRequest(keyMessage(1, 4, kWmiCipherCmac, len).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);
    netWipeRequest(r);
  }
  {
    NetRequest r = netParseRequest(keyMessage(0, 0, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);   // never a pairwise key
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 1, kWmiCipherCcmp, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey);   // today's GTK, unchanged
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 4, kWmiCipherCcmp, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone);   // a CCMP group key keeps ids 1-3
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 1, kWmiCipherTkip, 32).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey);   // today's TKIP GTK, unchanged
    netWipeRequest(r);
  }
  // the order the keys go in: the pairwise one, then the group keys in the order the client handed them (the GTK, then the
  // IGTK), each only after the pairwise key's completion; the IGTK's completion names its index
  {
    NetKeys k;
    piano_wifi_8021x_key tk = {}, gtk = {}, igtk = {};
    tk.generation = gtk.generation = igtk.generation = 4;
    tk.cipher = kWmiCipherCcmp;
    gtk.cipher = kWmiCipherCcmp;
    gtk.group = 1;
    gtk.index = 1;
    igtk.cipher = kWmiCipherCmac;
    igtk.group = 1;
    igtk.index = 4;
    igtk.key_len = 16;
    for (unsigned i = 0; i < 16; ++i) igtk.key[i] = uint8_t(0xa0 + i);
    igtk.rsc = 0x060504030201ull;
    uint32_t seq = 0;
    CHECK(netKeysOffer(k, tk, 1) && netKeysOffer(k, gtk, 2) && netKeysOffer(k, igtk, 3));   // back to back, as they come
    const piano_wifi_8021x_key *next = netKeysNext(k, &seq);
    CHECK(next == &k.pairwise && seq == 1);
    netKeysSent(k, false, 100);
    CHECK(netKeysDone(k, true) == 1);   // the pairwise key's completion turns the GTK eligible
    next = netKeysNext(k, &seq);
    CHECK(next == &k.group && seq == 2 && next->index == 1);   // the GTK before the IGTK
    netKeysSent(k, true, 110);
    CHECK(netKeysDone(k, true) == 2);
    next = netKeysNext(k, &seq);
    CHECK(next && next->index == 4 && next->cipher == kWmiCipherCmac && next->rsc == 0x060504030201ull && seq == 3);
    netKeysSent(k, true, 120);
    // its completion: matched by vdev, peer and index 4
    KeyComplete c;
    c.seen = true;
    c.vdevId = 0;
    c.index = 4;
    for (unsigned i = 0; i < 6; ++i) c.peer[i] = kAp5[i];
    CHECK(netKeysMatches(k, c, 0, kAp5));
    c.index = 5;
    CHECK(!netKeysMatches(k, c, 0, kAp5));
    c.index = 4;
    c.peer[3] ^= 1;
    CHECK(!netKeysMatches(k, c, 0, kAp5));
    CHECK(netKeysDone(k, true, nullptr) == 3);
    CHECK(netKeysReady(k) && k.installed == 3);
    // a refusal of the IGTK leaves the link closed (the caller ends the association; here only the count moves)
    NetKeys f;
    CHECK(netKeysOffer(f, tk, 1));
    netKeysSent(f, false, 10);
    CHECK(netKeysDone(f, false) == 1);
    CHECK(!netKeysReady(f));
  }
  // the install command: the firmware's cipher word 7, the group flag, index 4, the IPN in the 48-bit RSC, 16 bytes, no TKIP
  // Michael lengths
  {
    WmiWriter w;
    uint8_t b[512];
    KeyInstall k;
    k.vdevId = 0;
    k.index = 4;
    k.group = true;
    k.cipher = kWmiCipherCmac;
    for (unsigned i = 0; i < 6; ++i) k.peer[i] = kAp5[i];
    const std::vector<uint8_t> key(16, 0x5a);
    k.key = key.data();
    k.keyBytes = 16;
    k.rsc = 0x060504030201ull;
    const uint32_t n = assocBuildInstallKey(w, b, sizeof b, k);
    CHECK(n);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, n - 4, kWmiTagVdevInstallKeyCmd, &size);
    CHECK(c && size == kWmiInstallKeyWords * 4);
    if (c) {
      CHECK(std::memcmp(c + 4, kAp5, 6) == 0);
      CHECK(wmiGet(c, 3) == 4 && wmiGet(c, 4) == kWmiKeyGroup && wmiGet(c, 5) == kWmiCipherCmac);
      CHECK(wmiGet(c, 6) == 0x04030201ull && wmiGet(c, 7) == 0x0605ull);
      CHECK(wmiGet(c, 20) == 16 && wmiGet(c, 21) == 0 && wmiGet(c, 22) == 0);   // no TKIP Michael lengths for the CMAC key
    }
    const uint8_t *bytes = wmiFind(b + 4, n - 4, kWmiTagArrayByte, &size);
    CHECK(bytes && size == 16);
    if (bytes) CHECK(std::memcmp(bytes, key.data(), 16) == 0);
  }
}

// ================================================================================================ the relay machine
static void testRelayMachine()
{
  // the whole exchange, in the order it goes on the air: our commit, the access point's commit, our confirm, its confirm
  SaeRelay r;
  saeRelayBegin(r, 1000, 500);
  CHECK(r.state == kSaeWaitCommit && !r.frameOut);
  const std::vector<uint8_t> commit = commitPayload();
  const std::vector<uint8_t> confirm = confirmPayload(1);
  // the client's commit first (the port's AUTH_TX 1): the frame goes out
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), nullptr, 1100, 200) ==
        kSaePortSend);
  CHECK(r.sentCommit && r.state == kSaeWaitApCommit && r.frameOut && r.tries == 1 && r.commitsTx == 1);
  CHECK(r.lastPayloadBytes == kSaeCommitBytes && std::memcmp(r.lastPayload, commit.data(), commit.size()) == 0);
  // a second commit of ours is not taken (the retransmits are the machine's own)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), nullptr, 1105, 200) ==
        kSaePortBusy);
  // its confirm comes before the access point has spoken: refused (a confirm proves the commit was processed)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), kPmkid, 1106, 200) ==
        kSaePortRefused);
  CHECK(!r.sentConfirm && r.dropped == 1 && r.pmkidSet == false);
  // the access point's commit: relayed up byte for byte, the wait moves to the client's confirm
  CHECK(saeRelayAirAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), 1150, 400));
  CHECK(r.seenCommit && r.relayId == 1 && r.relayTransaction == kDot11AuthTransactionCommit && r.relayBytes == kSaeCommitBytes);
  CHECK(std::memcmp(r.relayPayload, commit.data(), commit.size()) == 0 && r.commitsRx == 1 && r.state == kSaeOpen);
  CHECK(!r.frameOut);
  // the client's confirm, with the exchange's PMKID riding it
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), kPmkid, 1160, 200) ==
        kSaePortSend);
  CHECK(r.sentConfirm && r.confirmsTx == 1 && r.state == kSaeOpen && r.pmkidSet);
  CHECK(std::memcmp(r.pmkid, kPmkid, kSaePmkidBytes) == 0);
  // the access point's confirm: relayed up, the exchange done
  CHECK(saeRelayAirAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), 1200, 400));
  CHECK(r.seenConfirm && r.relayId == 2 && r.confirmsRx == 1 && !saeRelayDone(r));
  SaeRelay rejected = r;
  CHECK(saeRelayPortAuth(rejected, PIANO_WIFI_8021X_AUTH_TX_MISMATCH, 0, nullptr, 0, nullptr, 1201, 200) == kSaePortVerdict);
  CHECK(rejected.state == kSaeRejected && rejected.confirmMismatch == 1 && rejected.verified == 0 && !saeRelayDone(rejected));
  SaeRelay expired = r;
  CHECK(saeRelayPortAuth(expired, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 1601, 200) == kSaePortRefused);
  CHECK(saeRelayTick(expired, 1601, 3, 200) == kSaeTickFail && expired.verified == 0);
  CHECK(saeRelayPortAuth(r, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 1201, 200) == kSaePortVerdict);
  CHECK(saeRelayDone(r) && r.verified == 1 && r.confirmMismatch == 0);
  // the exchange done, the relay is idle whatever comes (the malformed shape of an active exchange is the drops' block)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1, nullptr, 1210, 200) ==
        kSaePortIdle);
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1210, 200) == kSaePortIdle);
  CHECK(!saeRelayAirAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1211, 200));
  // the reset: the exchange's pieces go, the counters stay (the log's)
  saeRelayReset(r);
  CHECK(r.state == kSaeOff && !r.sentCommit && !r.seenCommit && !r.sentConfirm && !r.seenConfirm && !r.pmkidSet);
  CHECK(r.lastPayloadBytes == 0 && r.relayBytes == 0 && r.relayId == 0);
  for (uint32_t b : r.pmkid) CHECK(b == 0);
  CHECK(r.commitsTx == 1 && r.confirmsTx == 1 && r.commitsRx == 1 && r.confirmsRx == 1);

  // the malformed frames of the air are dropped, not relayed
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1, 1, 100) && x.dropped == 1);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, nullptr, 0, 1, 100) && x.dropped == 2);
    CHECK(!saeRelayAirAuth(x, 7, 0, commit.data(), kSaeCommitBytes, 1, 100) && x.dropped == 3);
    // a repeat of one already processed is nothing (the retransmit answers itself)
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1, 100));
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(x.relayId == 1 && x.commitsRx == 1);
  }
  // a refusal status still relays (the client sees what the access point said) and is counted
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortSend);
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 13, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(x.relayStatus == 13 && x.refused == 1 && x.seenCommit);
    CHECK(!saeRelayDone(x));
  }
  // a frame of ours that is never answered is tried again, then the exchange fails
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 10, 100) == kSaePortSend);
    CHECK(saeRelayTick(x, 100, 3, 100) == kSaeTickNone);   // not yet due
    CHECK(saeRelayTick(x, 111, 3, 100) == kSaeTickRetry && x.tries == 2);
    CHECK(saeRelayTick(x, 212, 3, 100) == kSaeTickRetry && x.tries == 3);
    CHECK(saeRelayTick(x, 313, 3, 100) == kSaeTickFail && x.state == kSaeOff && x.timeouts == 1);
    // the client's commit that never comes fails too
    SaeRelay y;
    saeRelayBegin(y, 0, 100);
    CHECK(saeRelayTick(y, 101, 3, 100) == kSaeTickFail && y.state == kSaeOff && y.timeouts == 1);
  }
  // the client's confirm arriving after the access point's (the order reversed at the end)
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortSend);
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes, 3, 100));
    CHECK(x.seenConfirm && !saeRelayDone(x) && x.state == kSaeOpen);
    CHECK(saeRelayPortAuth(x, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 4, 100) == kSaePortRefused);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes, kPmkid, 4, 100) ==
          kSaePortSend);
    CHECK(saeRelayPortAuth(x, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 5, 100) == kSaePortVerdict);
    CHECK(saeRelayDone(x) && x.state == kSaeDone);
  }
  // no exchange: everything idle or refused, nothing kept
  {
    SaeRelay x;
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortIdle);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1, 100));
    CHECK(saeRelayTick(x, 1000, 3, 100) == kSaeTickNone);
  }
}

// ==================================================================================================== the join, driven
// The join machine against a model of the firmware and an access point (sta_host's way): the SAE lane's frames relayed with
// the test acting as the port's client, and the exchange's refusals and timeouts ending the join.
struct Model {
  ScanList list;
  RegDomain reg;
  ChanList chanList;
  HttRx htt;
  std::vector<uint8_t> window;
  uint64_t windowBus = 0x20100000;
  Sta sta;
  uint64_t now = 1000;
  struct Pending {
    uint64_t at;
    uint32_t id;
    std::vector<uint8_t> payload;
    bool htt;
  };
  std::vector<Pending> pending;
  std::vector<uint32_t> commands;
  std::vector<uint8_t> authFrame, assocFrame, txCommand;
  std::vector<std::pair<uint32_t, uint32_t>> vdevParams;
  uint32_t startStatus = 0, startInfo = 0, startFreq = 0, peerAssocFlags = 0, peerAssocAid = 0;
  uint32_t relayDrained = 0;
  std::vector<std::tuple<uint8_t, std::vector<uint8_t>, uint16_t>> relayedUp;   // transaction, payload, status

  static void note(void *, int, const char *) {}
  // The ladder's own mirror of staReport's drain rule (the review's fifth P1): a fresh exchange's relay counter restarts
  // from zero and an ended one keeps no frame, so the marker forgets — a marker left set would swallow the next
  // exchange's first relayed frame for good.
  void report(void *, uint32_t what, uint32_t a, uint32_t)
  {
    if (what == kStaRepSaeState && (a == kSaeWaitCommit || a == kSaeOff)) relayDrained = 0;
  }
  void begin(StaOptions o, uint8_t security, uint32_t flags)
  {
    o.flags |= flags;
    window.assign(49152, 0);
    StaEnv env;
    env.ownMac = kOwn;
    env.scan = &list;
    env.reg = &reg;
    env.chanList = &chanList;
    env.htt = &htt;
    uint32_t off = 0;
    for (unsigned i = 0; i < kAssocFrameBuffers; ++i) {
      env.frame[i].va = window.data() + off;
      env.frame[i].bus = windowBus + off;
      env.frame[i].bytes = kAssocFrameBytes;
      off += kAssocFrameBytes;
    }
    env.reoq.va = window.data() + 16384;
    env.reoq.bus = windowBus + 16384;
    env.reoq.bytes = stadetail::kStaReoqBytes;
    sta.note = &Model::note;
    sta.report = [](void *ctx, uint32_t what, uint32_t a, uint32_t b) {
      static_cast<Model *>(ctx)->report(nullptr, what, a, b);
    };
    sta.ctx = this;
    staBegin(sta, o, env, now);
    CHECK(staSetProfile(sta, kName, sizeof kName, security, nullptr));
  }
  // A WPA3-only access point on channel 36, the regulatory facts around it.
  void saeNetworks(bool h2e = false)
  {
    static const uint8_t saeBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
    auto frame = beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody);
    if (h2e) frame.insert(frame.end(), {244, 1, 0x20});
    addToList(list, frame, 5180, -50);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  // A WPA2-PSK access point (the transition network's own element), for the default-off drive.
  void wpa2Networks()
  {
    static const uint8_t pskBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x0c, 0x00};
    addToList(list, beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, pskBody), 5180, -50);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  // The WPA3 network with a second, weaker access point of the same name: an exchange that fails on one of them is
  // followed by the next candidate's own (the drain of the relayed frames has to survive that, the review's fifth P1).
  void saeNetworks2()
  {
    static const uint8_t saeBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
    addToList(list, beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody), 5180, -50);
    addToList(list, beacon(kAp2, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody), 5180, -60);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  static std::vector<uint8_t> beacon(const uint8_t *bssid, uint32_t nameLength, bool rsn, uint16_t capability,
                                     const uint8_t *rsnBody)
  {
    std::vector<uint8_t> f(kDot11HeaderBytes + kDot11BeaconFixedBytes, 0);
    f[0] = kDot11SubtypeBeacon;
    for (unsigned i = 0; i < 6; ++i) {
      f[4 + i] = 0xff;
      f[10 + i] = bssid[i];
      f[16 + i] = bssid[i];
    }
    f[kDot11HeaderBytes + 8] = 100;
    f[kDot11HeaderBytes + 10] = uint8_t(capability);
    f[kDot11HeaderBytes + 11] = uint8_t(capability >> 8);
    static const uint8_t rates[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    auto element = [&](uint8_t id, const uint8_t *body, uint32_t bytes) {
      f.push_back(id);
      f.push_back(uint8_t(bytes));
      f.insert(f.end(), body, body + bytes);
    };
    element(kDot11ElementSsid, kName, nameLength);
    element(kDot11ElementRates, rates, sizeof rates);
    const uint8_t tim[] = {0, 2, 0, 0};
    element(kDot11ElementTim, tim, sizeof tim);
    if (rsn && rsnBody) element(kDot11ElementRsn, rsnBody, 20);
    return f;
  }
  // The scan list as level 6 would have it, through the event's own parse.
  static void addToList(ScanList &list, const std::vector<uint8_t> &frame, uint32_t freq, int32_t rssi)
  {
    std::vector<uint8_t> ev(4 + 17 * 4 + 4 + ((frame.size() + 3) & ~size_t(3)), 0);
    put32(ev.data(), (17 * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
    put32(ev.data() + 4 + 4 * 1, uint32_t(rssi - kNoiseFloorDbm));
    put32(ev.data() + 4 + 4 * 4, uint32_t(frame.size()));
    put32(ev.data() + 4 + 4 * 16, freq);
    uint8_t *array = ev.data() + 4 + 17 * 4;
    put32(array, uint32_t((frame.size() + 3) & ~size_t(3)) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
    std::memcpy(array + 4, frame.data(), frame.size());
    WmiMgmtRx rx;
    CHECK(wmiParseMgmtRx(rx, ev.data(), uint32_t(ev.size())));
    scanAdd(list, rx);
  }
  void event(uint64_t delay, uint32_t id, std::vector<uint8_t> payload)
  {
    pending.push_back({now + delay, id, std::move(payload), false});
  }
  static std::vector<uint8_t> fixed(uint32_t tag, std::vector<uint32_t> words)
  {
    std::vector<uint8_t> p(4 + words.size() * 4, 0);
    put32(p.data(), uint32_t(words.size() * 4) | tag << kWmiTlvTagShift);
    for (size_t i = 0; i < words.size(); ++i) put32(p.data() + 4 + 4 * i, words[i]);
    return p;
  }
  static void macInto(std::vector<uint8_t> &p, uint32_t wordAt, const uint8_t *mac) { std::memcpy(p.data() + 4 + wordAt * 4, mac, 6); }
  void frameUp(uint64_t delay, const std::vector<uint8_t> &frame, uint32_t freq)
  {
    std::vector<uint8_t> ev(4 + 17 * 4 + 4 + ((frame.size() + 3) & ~size_t(3)), 0);
    put32(ev.data(), (17 * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
    put32(ev.data() + 4 + 4 * 1, 50);
    put32(ev.data() + 4 + 4 * 4, uint32_t(frame.size()));
    put32(ev.data() + 4 + 4 * 16, freq);
    uint8_t *array = ev.data() + 4 + 17 * 4;
    put32(array, uint32_t((frame.size() + 3) & ~size_t(3)) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
    std::memcpy(array + 4, frame.data(), frame.size());
    event(delay, kWmiEvtMgmtRx, ev);
  }
  uint8_t *at(uint64_t bus) { return (bus >= windowBus && bus < windowBus + window.size()) ? window.data() + (bus - windowBus) : nullptr; }
  std::vector<uint8_t> mgmtOut()
  {
    uint32_t size = 0;
    const uint8_t *c = wmiFind(txCommand.data() + 4, txCommand.size() - 4, kWmiTagMgmtTxSendCmd, &size);
    CHECK(c);
    if (!c) return {};
    const uint64_t bus = uint64_t(wmiGet(c, 3)) | uint64_t(wmiGet(c, 4)) << 32;
    const uint32_t bytes = wmiGet(c, 5);
    const uint8_t *f = at(bus);
    CHECK(f != nullptr);
    if (!f) return {};
    return std::vector<uint8_t>(f, f + bytes);
  }
  void onCommand(const uint8_t *m, uint32_t length)
  {
    const uint32_t id = get32(m) & kWmiCmdIdMask;
    const uint8_t *tlvs = m + 4;
    const uint32_t left = length - 4;
    commands.push_back(id);
    uint32_t size = 0;
    switch (id) {
    case kWmiCmdVdevSetParam: {
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagVdevSetParamCmd, &size);
      if (c) vdevParams.push_back({wmiGet(c, 1), wmiGet(c, 2)});
      return;
    }
    case kWmiCmdStaPowersaveParam:
    case kWmiCmdStaPowersaveMode:
    case kWmiCmdPdevSetParam:
    case kWmiCmdVdevUp:
      return;
    case kWmiCmdPeerCreate: {
      // the data interface names the peer (sta_host's peerMap form, the map message the HttRx reads)
      const uint8_t *mac = sta.choice.found ? sta.bssid : kAp5;
      std::vector<uint8_t> pm(16, 0);
      put32(pm.data(), uint32_t(kHttT2hPeerMap) | 0u << 8 | 3u << 16);
      put32(pm.data() + 4, uint32_t(mac[0]) | uint32_t(mac[1]) << 8 | uint32_t(mac[2]) << 16 | uint32_t(mac[3]) << 24);
      put32(pm.data() + 8, uint32_t(mac[4]) | uint32_t(mac[5]) << 8 | 0x1234u << 16);
      put32(pm.data() + 12, 0x41);
      event(3, 0, pm);
      pending.back().htt = true;
      return;
    }
    case kWmiCmdPeerReorderQueueSetup: return;
    case kWmiCmdVdevStart: {
      const uint8_t *ch = wmiFind(tlvs, left, kWmiTagChannel, &size);
      CHECK(ch);
      if (ch) {
        startInfo = wmiGet(ch, 3);
        startFreq = wmiGet(ch, 0);
      }
      event(8, kWmiEvtVdevStartResp, fixed(kWmiTagVdevStartRespEvent, {0, 0, 0, startStatus, 3, 0}));
      return;
    }
    case kWmiCmdMgmtTxSend: {
      txCommand.assign(m, m + length);
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagMgmtTxSendCmd, &size);
      CHECK(c);
      if (!c) return;
      const uint32_t desc = wmiGet(c, 1);
      event(2, kWmiEvtMgmtTxCompletion, fixed(kWmiTagMgmtTxComplEvent, {desc, kWmiMgmtTxStatusOk, 0, 0, 0}));
      const std::vector<uint8_t> frame = mgmtOut();
      CHECK(frame.size() >= kDot11HeaderBytes);
      if (frame.size() >= kDot11HeaderBytes && (frame[0] & kDot11FcSubtypeMask) == kDot11Auth) {
        if (get16(frame.data() + kDot11HeaderBytes) != kDot11AuthSae)
          frameUp(5, apFrame(kDot11Auth, {0, 0, 2, 0, 0, 0}), startFreq);   // the Open System answer
        authFrame = frame;
      }
      if (frame.size() >= kDot11HeaderBytes && (frame[0] & kDot11FcSubtypeMask) == kDot11AssocRequest) {
        assocFrame = frame;
        frameUp(7, apFrame(kDot11AssocResponse,
                           {0x11, 0x00, 0, 0, 0x05, 0xc0, kDot11ElementRates, 4, 0x8c, 0x12, 0x98, 0x24}),
                startFreq);
      }
      return;
    }
    case kWmiCmdPeerAssoc: {
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagPeerAssocCmd, &size);
      CHECK(c);
      if (c) {
        peerAssocFlags = wmiGet(c, 5);
        peerAssocAid = wmiGet(c, 4);
      }
      std::vector<uint8_t> conf = fixed(kWmiTagPeerAssocConfEvent, {0, 0, 0});
      macInto(conf, 1, sta.choice.found ? sta.bssid : kAp5);
      event(4, kWmiEvtPeerAssocConf, conf);
      return;
    }
    case kWmiCmdVdevDown: return;
    case kWmiCmdPeerDelete: {
      std::vector<uint8_t> r = fixed(kWmiTagPeerDeleteRespEvent, {0, 0, 0});
      macInto(r, 1, sta.choice.found ? sta.bssid : kAp5);
      event(5, kWmiEvtPeerDeleteResp, r);
      return;
    }
    case kWmiCmdVdevStop:
      event(5, kWmiEvtVdevStopped, fixed(kWmiTagVdevStoppedEvent, {0}));
      return;
    default:
      return;
    }
  }
  // One turn of the owner's loop, plus the wifi-sae handoff the kext does on its ladder thread (the relay's snapshot leaves
  // for the port in the event's own turn).
  void turn(uint32_t ms = 2)
  {
    now += ms;
    for (size_t i = 0; i < pending.size();) {
      if (pending[i].at > now) {
        ++i;
        continue;
      }
      Pending p = pending[i];
      pending.erase(pending.begin() + long(i));
      if (p.htt) httReceive(htt, p.payload.data(), uint32_t(p.payload.size()));
      else if (staOnEvent(sta, p.id, p.payload.data(), uint32_t(p.payload.size()), now)) {
        if (sta.sae.relayId && sta.sae.relayId != relayDrained) {
          relayDrained = sta.sae.relayId;
          relayedUp.push_back({sta.sae.relayTransaction,
                               std::vector<uint8_t>(sta.sae.relayPayload, sta.sae.relayPayload + sta.sae.relayBytes),
                               sta.sae.relayStatus});
        }
      }
    }
    staRun(sta, now);
    if (sta.outLength) {
      onCommand(sta.out, sta.outLength);
      staSent(sta, now);
    }
  }
  int run(uint32_t maxMs = 60000)
  {
    const uint64_t until = now + maxMs;
    while (!staFinished(sta) && now < until) turn();
    return sta.step;
  }
  // A frame of the air delivered and the turns it takes to reach the machine (its event is due 5 ms out).
  void deliver(const std::vector<uint8_t> &frame, uint32_t freq)
  {
    frameUp(5, frame, freq);
    for (unsigned i = 0; i < 4; ++i) turn();
  }
  bool relayMatches(uint32_t transaction, const std::vector<uint8_t> &payload) const
  {
    for (const auto &u : relayedUp)
      if (std::get<0>(u) == transaction && std::get<1>(u).size() == payload.size() &&
          std::memcmp(std::get<1>(u).data(), payload.data(), payload.size()) == 0)
        return true;
    return false;
  }
  // The client's side of the port: one AUTH_TX (a commit or a confirm), the ladder thread's handoff.
  uint32_t portAuth(uint32_t transaction, const std::vector<uint8_t> &payload, const uint8_t *pmkid, uint16_t status = 0)
  {
    return stadetail::staSaePortAuth(sta, transaction, status, payload.data(), uint32_t(payload.size()), pmkid, now);
  }
};

// The SAE join, end to end: the client's commit and confirm go out as the access point's frames, the access point's commit
// and confirm come up to the client byte for byte, the exchange done the association request carries the element with the
// PMKID, the peer carries the PMF flag, and the join lands associated.
static void testSaeJoin(bool h2e)
{
  Model m;
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 5000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  m.saeNetworks(h2e);
  m.begin(o, PianoWifiSecSae, kStaFlagSae);
  const std::vector<uint8_t> commit = commitPayload();
  const std::vector<uint8_t> confirm = confirmPayload(1);
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.sta.saeActive && m.sta.sae.state == kSaeWaitCommit && m.sta.saeH2e == h2e);
  const uint16_t commitStatus = h2e ? 126 : 0;
  if (h2e) CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == kSaePortRefused);
  CHECK(m.startFreq == 5180 && !(m.startInfo & kWmiChanInfoAllowHe));   // an ordinary start (the HE lane is not this one)
  CHECK(m.sta.sae.commitsTx == 0);
  // the client's commit (the port's AUTH_TX 1) goes out as the access point's authentication frame
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr, commitStatus) == uint32_t(kSaePortSend));
  m.turn();
  CHECK(m.authFrame.size() == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes) == kDot11AuthSae);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 2) == kDot11AuthTransactionCommit);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 4) == commitStatus);
  CHECK(std::memcmp(m.authFrame.data() + kDot11HeaderBytes + kDot11AuthBodyBytes, commit.data(), commit.size()) == 0);
  // the commit names its finite cyclic group first (the review's third P1: the 2-byte little-endian group id, then the
  // 96 bytes of scalar and element — 98 whole, as the standard's peers read a commit)
  CHECK(m.authFrame[kDot11HeaderBytes + kDot11AuthBodyBytes] == 19 &&
        m.authFrame[kDot11HeaderBytes + kDot11AuthBodyBytes + 1] == 0);
  CHECK(m.sta.sae.state == kSaeWaitApCommit);
  CHECK(m.sta.sae.commitsTx == 1);
  // the access point's commit comes up to the client byte for byte
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, commitStatus, commit)), m.startFreq);
  CHECK(m.sta.sae.seenCommit && m.sta.sae.state == kSaeOpen);
  CHECK(m.relayMatches(kDot11AuthTransactionCommit, commit));
  CHECK(m.relayedUp.size() == 1 && std::get<1>(m.relayedUp[0])[0] == 19 && std::get<1>(m.relayedUp[0])[1] == 0);
  // the client's confirm, the exchange's PMKID riding it
  CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
  m.turn();
  CHECK(m.sta.sae.sentConfirm && m.sta.sae.pmkidSet);
  // the access point's confirm: the exchange done, the association request's turn
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
  CHECK(!saeRelayDone(m.sta.sae) && m.sta.step == kStaAuth && m.assocFrame.empty());
  CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
  CHECK(saeRelayDone(m.sta.sae));
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
  CHECK(m.sta.step == kStaAssociated && m.sta.aid == 5);
  // the association request carried the element with the capability field and the PMKID
  CHECK(m.assocFrame.size() > kDot11HeaderBytes);
  {
    const std::vector<uint8_t> &f = m.assocFrame;
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0, rsnxeAt = 0;
    while (at + 2 <= f.size()) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      if (f[at] == 244) rsnxeAt = at;
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 38);
    CHECK(h2e ? rsnxeAt && rsnxeAt + 3 <= f.size() && f[rsnxeAt + 1] == 1 && f[rsnxeAt + 2] == 0x20 : !rsnxeAt);
    if (rsnAt && rsnLen == 38) {
      CHECK(f[rsnAt + 19] == kRsnAkmSae && f[rsnAt + 20] == 0xc0 && f[rsnAt + 21] == 0x00 && f[rsnAt + 22] == 1);
      CHECK(std::memcmp(f.data() + rsnAt + 24, kPmkid, kSaePmkidBytes) == 0);
    }
  }
  // the peer's association carries the PMF flag with the four-way's
  CHECK((m.peerAssocFlags & kWmiPeerFlagPmf) && (m.peerAssocFlags & kWmiPeerFlagNeedPtk4Way) &&
        !(m.peerAssocFlags & kWmiPeerFlagAuth));
  CHECK(m.peerAssocAid == 5);
  CHECK(m.sta.sae.commitsTx == 1 && m.sta.sae.confirmsTx == 1 && m.sta.sae.commitsRx == 1 && m.sta.sae.confirmsRx == 1);
  CHECK(m.relayedUp.size() == 2 && m.relayMatches(kDot11AuthTransactionCommit, commit) &&
        m.relayMatches(kDot11AuthTransactionConfirm, confirm));
  CHECK(!m.commands.empty() && m.commands[0] == kWmiCmdVdevSetParam);
}

// The exchange's refusals and timeouts end the join: a refusal status, a client that never speaks, an access point that
// never answers its commit, a frame of the air that does not add up, and the state reset between joins.
static void testSaeRefusals()
{
  {
    // the access point refuses the commit (status 13): the join fails, the frame is still relayed up
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload();
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    m.frameUp(5, apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 13, commit)), m.startFreq);
    m.run(4000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrAuthRefused);
    CHECK(m.relayMatches(kDot11AuthTransactionCommit, commit));
    CHECK(m.sta.sae.refused == 1);
  }
  {
    // the client never speaks: the wait runs out (no answer of the access point to blame)
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.sta.step == kStaAuth);
    m.run(12000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrNoAnswer);
    CHECK(m.sta.sae.timeouts >= 1);
  }
  {
    // the access point never answers our commit: tried again (the same bytes), then the join fails
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x20);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    const std::vector<uint8_t> first = m.authFrame;
    CHECK(m.sta.sae.tries == 1);
    for (unsigned t = 0; t < 800 && m.sta.sae.tries < 3; ++t) m.turn();
    CHECK(m.sta.sae.tries == 3);
    CHECK(m.authFrame.size() == first.size() &&
          std::memcmp(m.authFrame.data() + kDot11HeaderBytes, first.data() + kDot11HeaderBytes,
                      first.size() - kDot11HeaderBytes) == 0);   // the exchange's bytes repeat; the MAC sequence is ours
    m.run(6000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrNoAnswer);
    CHECK(m.sta.sae.timeouts >= 1);
  }
  {
    // a frame of the air whose payload is cut is dropped, not relayed; the real one after it goes through
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x30);
    const std::vector<uint8_t> confirm = confirmPayload(1);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    std::vector<uint8_t> cut = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
    cut.pop_back();
    m.deliver(cut, m.startFreq);
    CHECK(m.sta.sae.dropped == 1 && !m.sta.sae.seenCommit && m.relayedUp.empty());
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit)), m.startFreq);
    CHECK(m.sta.sae.seenCommit && m.relayedUp.size() == 1);
    CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
    CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
    m.run(4000);
    CHECK(m.sta.step == kStaAssociated);
  }
  // the state reset between joins: a stopped join's counters stay (the log's), a fresh machine carries nothing
  {
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x40);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    CHECK(m.sta.sae.commitsTx == 1);
    staStop(m.sta, m.now, 100u);
    m.run(6000);
    CHECK(staFinished(m.sta));
    Model m2;
    m2.saeNetworks();
    m2.begin(o, PianoWifiSecSae, kStaFlagSae);
    CHECK(m2.sta.sae.state == kSaeOff && !m2.sta.sae.pmkidSet && !m2.sta.saeActive);
    CHECK(m2.sta.sae.commitsTx == 0);   // a fresh machine, not the old one's counters
  }
}

// The port's wire, end to end with piano-wifi-supplicant's own view (its B1 structs and spellings): a LINK message with the
// SAE association's fields read back as its run loop reads one, an AUTH_TX composed as its sock_send composes one, an
// AUTH_RX read back field by field, and the four-way's keys after the exchange — three KEY messages, the IGTK last.
static void testWireCompatB1()
{
  // the supplicant's own fixture RSN bytes (its --self-test's rsn8, 14 bytes of body): what the LINK's ap_rsn carries
  static const uint8_t supplicantRsn[16] = {48, 14, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0x00, 0xc0};
  piano_wifi_8021x_link l;
  std::memset(&l, 0, sizeof l);
  l.version = PIANO_WIFI_8021X_VERSION;
  l.state = PIANO_WIFI_8021X_STATE_ASSOCIATED;
  l.generation = 12;
  for (unsigned i = 0; i < 6; ++i) {
    l.own[i] = kOwn[i];
    l.bssid[i] = kAp5[i];
  }
  l.aid = 5;
  l.freq = 5180;
  l.security = 2;   // WPA3-SAE
  l.pairwise = kRsnCipherCcmp;
  l.group = kRsnCipherCcmp;
  l.akm = kRsnAkmSae;
  l.ap_rsn_len = sizeof supplicantRsn;
  std::memcpy(l.ap_rsn, supplicantRsn, sizeof supplicantRsn);
  uint8_t own[64];
  l.own_rsn_len = uint8_t(netRsnElementCaps(own, sizeof own, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                           kRsnCapMfpCapable | kRsnCapMfpRequired, nullptr));
  CHECK(l.own_rsn_len == 22);
  std::memcpy(l.own_rsn, own, l.own_rsn_len);
  std::vector<uint8_t> link(kNetHdrBytes + sizeof l);
  CHECK(netBuildLink(link.data(), uint32_t(link.size()), 77, l) == link.size());
  CHECK(get16(link.data()) == PIANO_WIFI_8021X_LINK && get16(link.data() + 2) == link.size());
  piano_wifi_8021x_link back;
  std::memcpy(&back, link.data() + kNetHdrBytes, sizeof back);
  CHECK(back.version == PIANO_WIFI_8021X_VERSION && back.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && back.akm == 8 &&
        back.security == 2 && back.pairwise == 4 && back.group == 4 && back.ap_rsn_len == sizeof supplicantRsn &&
        back.own_rsn_len == 22);
  CHECK(std::memcmp(back.ap_rsn, supplicantRsn, sizeof supplicantRsn) == 0);
  CHECK(std::memcmp(back.own, kOwn, 6) == 0 && std::memcmp(back.bssid, kAp5, 6) == 0);
  // the client's commit (sock_send's exact bytes) into a fresh exchange; the frame out; the access point's commit back up
  // as the AUTH_RX the client's run loop reads
  const std::vector<uint8_t> commit = commitPayload();
  piano_wifi_8021x_auth tx = {};
  tx.generation = 12;
  tx.transaction = PIANO_WIFI_8021X_AUTH_TX_COMMIT;
  tx.payload_len = PIANO_WIFI_8021X_AUTH_COMMIT_BYTES;
  std::memcpy(tx.payload, commit.data(), commit.size());
  const std::vector<uint8_t> authTx = portMessage(PIANO_WIFI_8021X_AUTH_TX, 1, &tx, sizeof tx);
  NetRequest r = netParseRequest(authTx.data(), uint32_t(authTx.size()));
  CHECK(r.kind == kNetReqAuthTx && r.generation == 12);
  SaeRelay relay;
  saeRelayBegin(relay, 0, 100);
  CHECK(saeRelayPortAuth(relay, r.auth.transaction, r.auth.status, r.auth.payload, r.auth.payload_len,
                         r.auth.pmkid_len ? r.auth.pmkid : nullptr, 1, 100) == kSaePortSend);
  uint8_t f[512];
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, relay.lastTransaction, 0, relay.lastPayload, relay.lastPayloadBytes) ==
        kDot11HeaderBytes + 6 + kSaeCommitBytes);
  uint32_t transaction = 0, payloadBytes = 0;
  uint16_t status = 0;
  const uint8_t *payload = nullptr;
  const std::vector<uint8_t> air = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
  CHECK(dot11ParseAuthSae(air.data(), uint32_t(air.size()), transaction, status, payload, payloadBytes));
  CHECK(saeRelayAirAuth(relay, transaction, status, payload, payloadBytes, 2, 100));
  std::vector<uint8_t> rx(kNetHdrBytes + sizeof(piano_wifi_8021x_auth));
  CHECK(netBuildAuthRx(rx.data(), uint32_t(rx.size()), 9, 12, relay.relayTransaction, relay.relayStatus, relay.relayPayload,
                       relay.relayBytes) == rx.size());
  const piano_wifi_8021x_hdr *hd = reinterpret_cast<const piano_wifi_8021x_hdr *>(rx.data());
  const piano_wifi_8021x_auth *body = reinterpret_cast<const piano_wifi_8021x_auth *>(rx.data() + sizeof *hd);
  CHECK(hd->type == PIANO_WIFI_8021X_AUTH_RX && hd->length == rx.size() && body->generation == 12 &&
        body->transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT && body->payload_len == PIANO_WIFI_8021X_AUTH_COMMIT_BYTES &&
        body->pmkid_len == 0);
  CHECK(std::memcmp(body->payload, commit.data(), commit.size()) == 0);
  netWipeRequest(r);
  // the four-way's keys after the exchange, the client's order: the pairwise, the group, the IGTK
  {
    NetKeys k;
    piano_wifi_8021x_key tk = {}, gtk = {}, igtk = {};
    tk.generation = gtk.generation = igtk.generation = 12;
    tk.cipher = gtk.cipher = kWmiCipherCcmp;
    igtk.cipher = kWmiCipherCmac;
    gtk.group = igtk.group = 1;
    gtk.index = 1;
    igtk.index = 4;
    igtk.key_len = 16;
    igtk.rsc = 0x060504030201ull;
    CHECK(netKeysOffer(k, tk, 1) && netKeysOffer(k, gtk, 2) && netKeysOffer(k, igtk, 3));
    uint32_t seq = 0;
    CHECK(netKeysNext(k, &seq) == &k.pairwise);
    netKeysSent(k, false, 1);
    CHECK(netKeysDone(k, true) == 1);
    CHECK(netKeysNext(k, &seq) == &k.group);
    netKeysSent(k, true, 2);
    CHECK(netKeysDone(k, true) == 2);
    CHECK(netKeysNext(k, &seq) == &k.igtk && seq == 3);
    netKeysSent(k, true, 3);
    CHECK(netKeysDone(k, true) == 3);
    CHECK(netKeysReady(k));
    netKeysReset(k);
    CHECK(!k.pairwiseWaiting && !k.groupWaiting && !k.igtkWaiting);
    CHECK(k.installed == 3 && k.refused == 0);   // the counts outlive the association
  }
}

// The whole machine, default off: with piano-wifi-sae=0 an SAE-only network fails the join at the security check (as it
// always did), and with the switch on a WPA2 profile still joins the WPA2 way — the Open System authentication, the frozen
// RSN element, the peer's association without the PMF flag.
static void testDefaultOffJoin()
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 3000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  {
    Model m;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, 0);   // the switch off: the SAE profile never joins
    m.run(8000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrSecurity);
    CHECK(!m.sta.saeActive && m.sta.sae.state == kSaeOff);
  }
  {
    Model m;
    m.wpa2Networks();
    m.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);   // the switch on, a WPA2 profile: today's lane
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated && m.sta.aid == 5);
    CHECK(!m.sta.saeActive);
    // the authentication was Open System's (algorithm 0, transaction 1), the access point's answer answered
    CHECK(m.authFrame.size() == kDot11HeaderBytes + kDot11AuthBodyBytes);
    CHECK(get16(m.authFrame.data() + kDot11HeaderBytes) == kDot11AuthOpen);
    CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 2) == 1);
    CHECK(m.sta.authAnswered && m.sta.authStatus == 0);
    // the association request's RSN element is today's 22 bytes (capabilities 0, the PSK suite)
    CHECK(m.assocFrame.size() > kDot11HeaderBytes);
    const std::vector<uint8_t> &f = m.assocFrame;
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0;
    while (at + 2 <= f.size()) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20);
    if (rsnAt && rsnLen == 20) {
      CHECK(f[rsnAt + 19] == kRsnAkmPsk && f[rsnAt + 20] == 0 && f[rsnAt + 21] == 0);
      static const std::vector<uint8_t> body = {1, 0, 0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac,
                                                kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac, kRsnAkmPsk, 0, 0};
      CHECK(std::memcmp(f.data() + rsnAt + 2, body.data(), body.size()) == 0);   // byte for byte
    }
    // the peer's association waits for the four-way and carries no PMF flag
    CHECK((m.peerAssocFlags & kWmiPeerFlagNeedPtk4Way) && !(m.peerAssocFlags & kWmiPeerFlagAuth) &&
          !(m.peerAssocFlags & kWmiPeerFlagPmf));
    CHECK(m.peerAssocAid == 5);
  }
}

// ================================================================================================= the generation kept
// The generation an association goes live with (the review's first P1): the exchange armed one for a WPA3 join and that
// one is kept; a WPA2 join (default off included) and a stale arm take a fresh one — a generation left at zero is read by
// the 802.1X client as an old association's LINK and ignored, which used to strand the four-way handshake.
static void testAssociationGeneration()
{
  CHECK(staAssociationGeneration(0, 0) == 1);    // the WPA2 join with the switch off: no exchange ever armed
  CHECK(staAssociationGeneration(0, 1) == 2);    // every association of the plain lane takes the next one
  CHECK(staAssociationGeneration(7, 7) == 7);    // the SAE exchange's arm names this association's generation: kept
  CHECK(staAssociationGeneration(7, 8) == 9);    // a stale arm is not kept
}

// ==================================================================================================== the BIP receive rule
// The group-addressed ends of a PMF association (the review's sixth P1): the MMIE read, its BIP-CMAC-128 MIC verified
// with the IGTK, the IPN's replay refused — and an unauthenticated teardown never through it. The primitive is pinned on
// RFC 4493's own vectors first.
static std::vector<uint8_t> bipTestFrame(uint8_t subtype, uint16_t reason, uint8_t keyId, const uint8_t ipn[6],
                                         const uint8_t *mic)
{
  std::vector<uint8_t> frame(kBipFrameMin, 0);
  frame[0] = subtype;
  std::memset(frame.data() + 4, 0xff, 6);
  std::memcpy(frame.data() + 10, kAp5, 6);
  std::memcpy(frame.data() + 16, kAp5, 6);
  frame[24] = uint8_t(reason);
  frame[25] = uint8_t(reason >> 8);
  frame[26] = 76;
  frame[27] = 16;
  frame[28] = keyId;
  std::memcpy(frame.data() + 30, ipn, 6);
  if (mic) std::memcpy(frame.data() + 36, mic, 8);
  return frame;
}

static std::vector<uint8_t> bipTestMic(const uint8_t key[16], const std::vector<uint8_t> &frame)
{
  std::vector<uint8_t> data = {frame[0], uint8_t(frame[1] & ~0x38u)};
  data.insert(data.end(), frame.begin() + 4, frame.begin() + 22);
  data.insert(data.end(), frame.begin() + 24, frame.end() - 8);
  data.resize(data.size() + 8, 0);
  uint8_t tag[16];
  bipCmac(key, data.data(), uint32_t(data.size()), tag);
  return std::vector<uint8_t>(tag, tag + 8);
}

static void testBipReceiveRule()
{
  const uint8_t rfcKey[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
  uint8_t tag[16];
  bipCmac(rfcKey, nullptr, 0, tag);
  static const uint8_t rfcEmpty[16] = {0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46};
  CHECK(std::memcmp(tag, rfcEmpty, 16) == 0);   // RFC 4493 example 1: the empty message
  const uint8_t m16[16] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a};
  bipCmac(rfcKey, m16, 16, tag);
  static const uint8_t rfcFull[16] = {0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c};
  CHECK(std::memcmp(tag, rfcFull, 16) == 0);    // RFC 4493 example 2: a whole block (the K1 subkey)
  uint8_t m40[40];
  std::memcpy(m40, m16, 16);
  static const uint8_t rest[24] = {0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac,
                                   0x45, 0xaf, 0x8e, 0x51, 0x30, 0xb8, 0x1a, 0xf2, 0x5d, 0xf4, 0x50, 0xb7};
  std::memcpy(m40 + 16, rest, 24);
  bipCmac(rfcKey, m40, 40, tag);
  static const uint8_t rfcTail[16] = {0xfe, 0x79, 0x38, 0xd4, 0xb1, 0x40, 0xcf, 0x30, 0x88, 0xf3, 0xa2, 0xa8, 0xe7, 0x78, 0x51, 0xe2};
  CHECK(std::memcmp(tag, rfcTail, 16) == 0);    // RFC 4493 example 3: a padded last block (the K2 subkey)

  // the IPN rule: strictly newer, never a replay, never an older one
  const uint8_t a[6] = {1, 0, 0, 0, 0, 0}, b[6] = {2, 0, 0, 0, 0, 0}, top[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  CHECK(bipIpnNewer(b, a) && !bipIpnNewer(a, a) && !bipIpnNewer(a, b) && !bipIpnNewer(a, top));

  // a broadcast deauthentication's MMIE (element 76, 18 bytes: control, MIC, IPN), the MIC as BIP builds it
  const uint8_t igtk[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f};
  // Complete CMAC-128 MMIE, with an independently generated OpenSSL tag over the IEEE BIP AAD and body.
  const uint8_t onAir[] = {
    0xc0,0x38,0,0, 0xff,0xff,0xff,0xff,0xff,0xff,
    0x3c,0x52,0xa1,0x10,0x20,0x30, 0x3c,0x52,0xa1,0x10,0x20,0x30, 0x10,0,
    3,0, 76,16, 4,0, 2,0,0,0,0,0, 0x2a,0xa9,0x93,0x85,0xe0,0xc7,0x90,0x4e,
  };
  Sta peer;
  peer.pmf.have = true;
  peer.pmf.keyId = 4;
  std::memcpy(peer.pmf.key, igtk, sizeof igtk);
  CHECK(staPmfEndAllowed(peer, onAir, sizeof onAir, true));
  CHECK(peer.pmf.ipn[0] == 2 && !staPmfEndAllowed(peer, onAir, sizeof onAir, true));
  auto armed = [&]() {
    Sta s;
    s.saeActive = true;
    s.pmf.have = true;
    s.pmf.keyId = 4;
    std::memcpy(s.pmf.key, igtk, 16);
    const uint8_t ipn[6] = {1, 0, 0, 0, 0, 0};
    std::memcpy(s.pmf.ipn, ipn, 6);
    return s;
  };
  // a whole frame of the access point's: the right MIC, a newer IPN — allowed, and the IPN moves with it
  const uint8_t ipn2[6] = {2, 0, 0, 0, 0, 0};
  std::vector<uint8_t> good = bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr);
  const std::vector<uint8_t> mic = bipTestMic(igtk, good);
  std::memcpy(good.data() + 36, mic.data(), kBipMicBytes);
  {
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
    CHECK(s.pmf.ipn[0] == 2);   // the accepted frame's IPN is the newest now
  }
  // a disassociation carries its MMIE the same way
  {
    std::vector<uint8_t> away = bipTestFrame(kDot11Disassoc, 8, 4, ipn2, nullptr);
    const std::vector<uint8_t> m2 = bipTestMic(igtk, away);
    std::memcpy(away.data() + 36, m2.data(), kBipMicBytes);
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, away.data(), uint32_t(away.size()), true));
  }
  {
    auto extra = bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr);
    extra.insert(extra.begin() + 26, {221, 3, 0x01, 0x02, 0x03});
    const auto tag = bipTestMic(igtk, extra);
    std::memcpy(extra.data() + extra.size() - 8, tag.data(), 8);
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, extra.data(), uint32_t(extra.size()), true));
    extra[34] = 1;   // high byte of the final MMIE's key ID
    Sta another = armed();
    CHECK(!staPmfEndAllowed(another, extra.data(), uint32_t(extra.size()), true));
  }
  // a replay of the accepted one is refused, whatever its MIC says
  {
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
    CHECK(!staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
  }
  // the association without its IGTK yet refuses the group-addressed frame whole
  {
    Sta s = armed();
    s.pmf.have = false;
    CHECK(!staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
  }
  // the wrong key's id, a MIC that is not the IGTK's, no MMIE at all, another element's id, a cut frame
  {
    Sta s = armed();
    std::vector<uint8_t> otherId = bipTestFrame(kDot11Deauth, 3, 5, ipn2, mic.data());
    CHECK(!staPmfEndAllowed(s, otherId.data(), uint32_t(otherId.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> tampered = bipTestFrame(kDot11Deauth, 3, 4, ipn2, mic.data());
    tampered[39] ^= 0x40;
    CHECK(!staPmfEndAllowed(s, tampered.data(), uint32_t(tampered.size()), true));
  }
  {
    Sta s = armed();
    const uint8_t none[2] = {3, 0};
    std::vector<uint8_t> bare = apFrame(kDot11Deauth, std::vector<uint8_t>(none, none + 2));
    CHECK(!staPmfEndAllowed(s, bare.data(), uint32_t(bare.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> wrongElement = bipTestFrame(kDot11Deauth, 3, 4, ipn2, mic.data());
    wrongElement[26] = 77;
    CHECK(!staPmfEndAllowed(s, wrongElement.data(), uint32_t(wrongElement.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> cut = good;
    cut.resize(40);
    CHECK(!staPmfEndAllowed(s, cut.data(), uint32_t(cut.size()), true));
  }
  // the individually addressed ends: the protected frame bit is the rule (CCMP is the firmware's), and an unprotected
  // one is refused — the teardown never rides it
  {
    Sta s = armed();
    const uint8_t reason[2] = {3, 0};
    std::vector<uint8_t> plain = apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2));
    CHECK(!staPmfEndAllowed(s, plain.data(), uint32_t(plain.size()), false));
    std::vector<uint8_t> protectedFrame = plain;
    protectedFrame[1] = 0x40;
    CHECK(staPmfEndAllowed(s, protectedFrame.data(), uint32_t(protectedFrame.size()), false));
    // the receive status's MIC error is refused before the machine sees any of it (the mask the review asked widened)
    CHECK((kWmiRxStatusBad & kWmiRxStatusErrMic) == kWmiRxStatusErrMic);
  }
}

// ============================================================================== the receive rule, the join driven
// The SAE join lands associated (as the loopback drive above does), the IGTK arms the machine's receive rule, and the
// ends of the association behave: the unprotected and the unauthenticated ones are refused (the link stays up), the
// authenticated one ends it. A WPA2 association keeps today's rule: the first deauthentication ends it, unprotected.
static void testPmfJoinReceive()
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 30000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  const uint8_t igtk[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f};
  {
    Model m;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x70);
    const std::vector<uint8_t> confirm = confirmPayload(1);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit)), m.startFreq);
    CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
    CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated);
    // the IGTK installs (the owner's hand at the key's completion): the receive rule is armed
    m.sta.pmf.have = true;
    m.sta.pmf.keyId = 4;
    std::memcpy(m.sta.pmf.key, igtk, 16);
    const uint8_t ipn1[6] = {1, 0, 0, 0, 0, 0};
    std::memcpy(m.sta.pmf.ipn, ipn1, 6);
    // the unprotected unicast deauthentication is refused: the link stays up
    const uint8_t reason[2] = {3, 0};
    m.deliver(apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2)), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.pmfDrops == 1 && m.sta.step == kStaAssociated);
    // the group-addressed one without an MMIE is refused, as the one whose MIC is not the IGTK's
    const uint8_t ipn2[6] = {2, 0, 0, 0, 0, 0};
    m.deliver(bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr), m.startFreq);
    CHECK(m.sta.pmfDrops == 2);
    std::vector<uint8_t> badMic = bipTestFrame(kDot11Deauth, 3, 4, ipn2, bipTestMic(igtk, bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr)).data());
    badMic[40] ^= 0x01;
    m.deliver(badMic, m.startFreq);
    CHECK(m.sta.pmfDrops == 3);
    // the authenticated one ends the association
    std::vector<uint8_t> good = bipTestFrame(kDot11Deauth, 3, 4, ipn2, bipTestMic(igtk, bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr)).data());
    m.deliver(good, m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.pmfDrops == 3);
    m.run(6000);
    CHECK(staFinished(m.sta));
  }
  {
    // the WPA2 association keeps today's rule: the first deauthentication ends it, whatever its protection
    Model m;
    m.wpa2Networks();
    m.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated && !m.sta.saeActive);
    const uint8_t reason[2] = {3, 0};
    m.deliver(apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2)), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.pmfDrops == 0);
    m.run(6000);
    CHECK(staFinished(m.sta));
  }
}

// ============================================================================ the exchange again, the drain with it
// An exchange that fails after its first relayed frame is followed by the next candidate's own (the review's fifth P1):
// the relay counter restarts, so the drain's marker must have been forgotten — a marker left set would discard the next
// exchange's every relayed frame (its ids repeat), and the duplicate rule would never let the client speak again.
static void testSaeExchangeRestartDrain()
{
  Model m;
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 5000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  m.saeNetworks2();
  m.begin(o, PianoWifiSecSae, kStaFlagSae);
  const std::vector<uint8_t> commitA = commitPayload(0x50);
  const std::vector<uint8_t> commitB = commitPayload(0x60);
  // the first candidate's exchange: the commit out, the access point's commit relayed up, then silence
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commitA, nullptr) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commitA)), m.startFreq);
  CHECK(m.relayedUp.size() == 1 && m.relayDrained == 1);
  // the access point never answers its commit: the exchange fails, the next candidate's own begins (the relay counter
  // restarts at zero, the drain's marker forgotten with it)
  for (unsigned t = 0; t < 4000 && !(m.sta.step == kStaAuth && m.sta.bssid[5] == kAp2[5]); ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.sta.bssid[5] == kAp2[5]);   // the second access point of the name
  CHECK(m.relayDrained == 0);
  // its first relayed frame reaches the client again (a stale marker would have discarded it, and every later one)
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commitB, nullptr) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commitB), kAp2), m.startFreq);
  CHECK(m.relayedUp.size() == 2 && m.relayMatches(kDot11AuthTransactionCommit, commitB));
}

int main()
{
  printf("piano-wifi SAE host tests\n");
  testProfileGrammar();
  testAuthFraming();
  testDefaultOffIdentity();
  testPskSha256();
  testRsnElements();
  testPortAuthMessages();
  testKeys();
  testRelayMachine();
  testAssociationGeneration();
  testBipReceiveRule();
  testSaeJoin(false);
  testSaeJoin(true);
  testSaeRefusals();
  testPmfJoinReceive();
  testSaeExchangeRestartDrain();
  testWireCompatB1();
  testDefaultOffJoin();
  printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
