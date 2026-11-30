/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_uefi_platform.h"
#include "uefi_picker_glue.h"

#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SE = 0x00a98000, TLMM = 0x0f100000, DEPTH = 4,
    CTL = 0, IO = 1, IRQ_CFG = 2, LATCH = 3,
    SLEEP = 3, SDA = 56, SCL = 57, HALL = 80, STATUS = 95, IRQ = 97, RESET = 188,
    M_STATUS = 0x040, FW = 0x068, IF_DISABLE = 0x064, CMD = 0x600, CTRL = 0x604,
    M_IRQ = 0x610, M_CLEAR = 0x618, TX = 0x700, RX = 0x780,
    TX_STATUS = 0x800, RX_STATUS = 0x804, IOS = 0x908,
    TX_LEN = 0x26c, RX_LEN = 0x270, TX_HW = 0xe24, RX_HW = 0xe28,
    DONE = 1, NACK = 1 << 10, WRITE = 1, READ = 2, STOP = 7,
    HEADER = 0x7fc0, CODE = 0x8000, CODE_BYTES = 508,
    FRAME = POGO_UEFI_FRAME_BYTES,
    L11B_BASE = 0x40a00, L14B_BASE = 0x41900
};

EFI_GUID gEfiSimpleFileSystemProtocolGuid = {0x964e5b22u, 0x6459u, 0x11d2u, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiFileInfoGuid = {0x09576e92u, 0x6d3fu, 0x11d2u, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiPartitionInfoProtocolGuid = {0x8cf2f62cu, 0xbc9bu, 0x4821u, {0x80, 0x8du, 0xec, 0x9e, 0xc4, 0x21, 0xa1, 0xa0}};
EFI_GUID gEfiEventExitBootServicesGuid = {0x27abf055u, 0xb1b8u, 0x4c26u, {0x80, 0x48, 0x74, 0x8f, 0x37, 0xba, 0xa2, 0xdf}};

static const EFI_GUID kClockGuid = {0x241afae6u, 0x885fu, 0x4f6cu, {0xa7, 0xea, 0xc2, 0x8e, 0xab, 0x79, 0xc3, 0xe5}};
static const EFI_GUID kRpmhGuid  = {0xe1d0b573u, 0xf29fu, 0x495du, {0x93, 0x52, 0xca, 0x0d, 0xd4, 0x2a, 0x0a, 0x74}};
static const EFI_GUID kDbGuid    = {0x1c34f691u, 0xd33du, 0x4e14u, {0xb8, 0xf8, 0x32, 0xc6, 0xc0, 0x29, 0xe9, 0x5b}};

typedef struct {
    uint64_t version;
    EFI_STATUS (EFIAPI *get_clock_id)(void *, const char *, UINTN *);
    EFI_STATUS (EFIAPI *enable_clock)(void *, UINTN);
    EFI_STATUS (EFIAPI *disable_clock)(void *, UINTN);
    EFI_STATUS (EFIAPI *is_clock_enabled)(void *, UINTN, uint8_t *);
    EFI_STATUS (EFIAPI *is_clock_on)(void *, UINTN, uint8_t *);
    EFI_STATUS (EFIAPI *set_clock_freq_hz)(void *, UINTN, uint32_t, uint32_t, uint32_t *);
    EFI_STATUS (EFIAPI *get_clock_freq_hz)(void *, UINTN, uint32_t *);
} mock_clock_protocol;

typedef struct {
    uint64_t revision;
    void *init;
    EFI_STATUS (EFIAPI *valid_drv)(uint32_t, uint8_t *);
    void *tcs_commands, *create_internal, *create_explicit;
    EFI_STATUS (EFIAPI *create_handle)(uint32_t, const char *, void **);
    void *invalidate, *register_callback;
    EFI_STATUS (EFIAPI *delete_handle)(void *);
    EFI_STATUS (EFIAPI *find_resource)(uint32_t, void **);
    EFI_STATUS (EFIAPI *churn_request)(void *, uint32_t);
    void *unused[7];
    EFI_STATUS (EFIAPI *issue_command)(void *, uint32_t, uint8_t, uint32_t, uint32_t, uint32_t *);
} mock_rpmh_protocol;

typedef struct {
    uint64_t revision;
    void *query;
    EFI_STATUS (EFIAPI *address)(void *, const char *, uint32_t *);
} mock_cmddb_protocol;

typedef struct {
    uint32_t data;
    uint8_t valid;
    uint8_t reserved[3];
    uint32_t dirty;
} mock_rpmh_vote;

typedef struct mock_rpmh_drv {
    uint32_t drv, state, priority;
    mock_rpmh_vote at_rpmh, local[3];
    struct mock_rpmh_drv *next;
} mock_rpmh_drv;

typedef struct {
    uint32_t address;
    mock_rpmh_drv *votes;
    void *pdc_votes;
} mock_rpmh_resource;

struct mock_volume {
    EFI_PARTITION_INFO_PROTOCOL part;
    bool has_fw;
    bool fw_is_dir;
    size_t fw_size;
    const uint8_t *fw_data;
};

struct mock_hw {
    uint32_t se[0x4000 / 4], tlmm[RESET + 1][4];
    uint64_t us;
    unsigned fences, phase, expected, tx_words, sent, rx_available, rx_used;
    unsigned rom_command, rom_state, blocks, loaded, power_on, power_off;
    unsigned frame_in, frame_out;
    uint8_t incoming[FRAME], wire[513], frames[8][FRAME], reg;
    uint8_t image[CODE + CODE_BYTES];
    bool held, stretch, running, nack_rom, nack_runtime, tx_residue, slow_prepare;
    uintptr_t drop_write;

    /* Clocks */
    bool clock_present, clock_se6_started;
    uint32_t clock_se6_hz;
    unsigned clock_refs[POGO_UEFI_CLOCK_COUNT];
    int fail_enable_clock;
    int fail_disable_clock;

    /* RPMh & CmdDb */
    bool rpmh_present, cmddb_present, rpmh_drv_valid;
    mock_rpmh_resource res[6];
    mock_rpmh_drv drv[6];
    uint32_t vote_log_addr[32];
    uint32_t vote_log_val[32];
    unsigned vote_log_count;
    unsigned handles_open;
    int fail_vote_at; /* 1-based issue index to fail */
    bool fail_delete_handle;
    bool bad_res_addr;

    /* ESP / Allocations / Events */
    struct mock_volume vol_ram, vol_esp;
    EFI_HANDLE handles[2];
    EFI_FILE_PROTOCOL root, file;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
    struct mock_volume *active_vol;
    size_t file_pos;
    unsigned allocs_live;
    EFI_EVENT_NOTIFY ebs_cb;
    void *ebs_ctx;
    unsigned ebs_created, ebs_closed;
    EFI_INPUT_KEY con_key;
    unsigned con_at, con_reads;
};

static struct mock_hw g;
static mock_clock_protocol g_clock;
static mock_rpmh_protocol g_rpmh;
static mock_cmddb_protocol g_db;

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

static uint32_t get32(const uint8_t *p, bool little)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value = (value << 8) | p[little ? 3 - i : i];
    return value;
}

static uint8_t byte_sum(const uint8_t *p, unsigned bytes)
{
    unsigned s = 0;
    for (unsigned i = 0; i < bytes; ++i)
        s += p[i];
    return (uint8_t)s;
}

/* Mock MMIO + Fence */
void MemoryFence(void) { ++g.fences; }

static void complete_write(void)
{
    g.reg = g.wire[0];
    if (g.stretch) {
        assert(g.expected == 1);
        g.held = true;
        return;
    }
    if (g.reg == 0x4c) {
        assert(g.running && g.expected == 67 && g.wire[7] == 0x25);
        if (g.wire[9]) ++g.power_on;
        else ++g.power_off;
        return;
    }
    assert(g.reg == 0x5c && !g.running);
    g.rom_command = g.wire[1];
    switch (g.rom_command) {
    case 0x04: case 0x05: break;
    case 0x06: g.rom_state = 1; break;
    case 0x07:
        g.loaded += get32(g.wire + 6, false);
        ++g.blocks;
        break;
    case 0x08: g.rom_state = 3; break;
    case 0x09: g.running = true; break;
    default: assert(false);
    }
}

static void tick_wire(void)
{
    if (g.phase && g.nack_rom && !g.running) {
        g.se[M_IRQ / 4] |= NACK;
        return;
    }
    if (g.phase && g.nack_runtime) {
        g.tx_words = 1; /* the error leaves a stale word queued */
        g.se[M_IRQ / 4] |= NACK;
        return;
    }
    if (g.phase == WRITE) {
        g.us += g.tx_words * 36;
        g.tx_words = 0;
        if (g.sent == g.expected) {
            complete_write();
            g.phase = 0;
            g.se[M_IRQ / 4] |= DONE;
        }
    } else if (g.phase == READ) {
        while ((g.rx_available - g.rx_used + 3) / 4 < DEPTH && g.rx_available < g.expected) {
            unsigned n = g.expected - g.rx_available;
            n = n < 4 ? n : 4;
            g.rx_available += n;
            g.us += n * 9;
        }
        if (g.rx_available == g.expected) {
            g.phase = 0;
            g.held = false;
            g.se[M_IRQ / 4] |= DONE;
        }
    }
}

UINT32 MmioRead32(UINTN address)
{
    ++g.us;
    if (address >= TLMM) {
        unsigned delta = (unsigned)(address - TLMM);
        return g.tlmm[delta / 0x1000][delta % 0x1000 / 4];
    }
    assert(address >= SE && address < SE + 0x4000);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] > 0);
    unsigned offset = (unsigned)(address - SE);
    switch (offset) {
    case M_STATUS: return g.se[offset / 4] | (g.phase != 0);
    case M_IRQ: tick_wire(); break;
    case TX_STATUS: return g.tx_words;
    case RX_STATUS: {
        unsigned bytes = g.rx_available - g.rx_used;
        uint32_t last = !g.phase && bytes ? (UINT32_C(1) << 31) | ((bytes % 4) << 28) : 0;
        return last | ((bytes + 3) / 4);
    }
    case RX: {
        unsigned bytes = g.rx_available - g.rx_used;
        assert(bytes);
        uint32_t word = 0;
        for (unsigned i = 0; i < 4 && i < bytes; ++i)
            word |= (uint32_t)g.incoming[g.rx_used++] << (i * 8);
        return word;
    }
    case IOS: return g.held ? 1u : g.se[offset / 4];
    default: break;
    }
    return g.se[offset / 4];
}

UINT32 MmioWrite32(UINTN address, UINT32 value)
{
    ++g.us;
    if (address == g.drop_write)
        return value;
    if (address >= TLMM) {
        unsigned delta = (unsigned)(address - TLMM);
        unsigned pin = delta / 0x1000, reg = delta % 0x1000 / 4;
        if (reg == IO)
            value |= g.tlmm[pin][IO] & 1u;
        g.tlmm[pin][reg] = value;
        return value;
    }
    assert(address >= SE && address < SE + 0x4000);
    unsigned offset = (unsigned)(address - SE);
    switch (offset) {
    case CMD:
        g.phase = value >> 27;
        if (g.phase == STOP) {
            g.held = false;
            g.phase = 0;
            g.se[M_IRQ / 4] |= DONE;
            return value;
        }
        if (g.phase == WRITE) {
            g.expected = g.se[TX_LEN / 4];
            g.sent = 0;
            g.stretch = (value & 4) != 0;
        } else {
            g.expected = g.se[RX_LEN / 4];
            g.rx_used = g.rx_available = 0;
            memset(g.incoming, 0, sizeof g.incoming);
            if (g.reg == 0x5c) {
                g.incoming[0] = g.rom_command == 0x04 ? 0xc8 : (uint8_t)g.rom_state;
            } else if (g.frame_out < g.frame_in) {
                memcpy(g.incoming, g.frames[g.frame_out++], FRAME);
            }
        }
        return value;
    case M_CLEAR: g.se[M_IRQ / 4] &= ~value; return value;
    case CTRL:
        g.phase = 0;
        if (!g.tx_residue)
            g.tx_words = 0;
        return value;
    case TX:
        ++g.tx_words;
        for (unsigned i = 0; i < 4; ++i) {
            if (g.sent < g.expected)
                g.wire[g.sent++] = (uint8_t)(value >> (8 * i));
        }
        return value;
    default:
        g.se[offset / 4] = value;
        return value;
    }
}

/* Mock Clock protocol */
static const char *const kClockNames[POGO_UEFI_CLOCK_COUNT] = {
    "gcc_qupv3_wrap_1_m_ahb_clk",
    "gcc_qupv3_wrap_1_s_ahb_clk",
    "gcc_qupv3_wrap1_core_2x_clk",
    "gcc_qupv3_wrap1_core_clk",
    "gcc_qupv3_wrap1_s6_clk"
};

static EFI_STATUS EFIAPI mock_get_clock_id(void *self, const char *name, UINTN *id)
{
    assert(self == &g_clock);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i) {
        if (strcmp(name, kClockNames[i]) == 0) {
            *id = 100 + i;
            return EFI_SUCCESS;
        }
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI mock_enable_clock(void *self, UINTN id)
{
    assert(self == &g_clock && id >= 100 && id < 100 + POGO_UEFI_CLOCK_COUNT);
    unsigned idx = (unsigned)(id - 100);
    if ((int)idx == g.fail_enable_clock)
        return EFI_DEVICE_ERROR;
    ++g.clock_refs[idx];
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_disable_clock(void *self, UINTN id)
{
    assert(self == &g_clock && id >= 100 && id < 100 + POGO_UEFI_CLOCK_COUNT);
    unsigned idx = (unsigned)(id - 100);
    if ((int)idx == g.fail_disable_clock)
        return EFI_DEVICE_ERROR;
    assert(g.clock_refs[idx] > 0);
    --g.clock_refs[idx];
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_is_clock_enabled(void *self, UINTN id, uint8_t *enabled)
{
    assert(self == &g_clock && id >= 100 && id < 100 + POGO_UEFI_CLOCK_COUNT);
    *enabled = g.clock_refs[id - 100] > 0 ? 1 : 0;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_is_clock_on(void *self, UINTN id, uint8_t *on)
{
    assert(self == &g_clock && id >= 100 && id < 100 + POGO_UEFI_CLOCK_COUNT);
    *on = g.clock_refs[id - 100] > 0 ? 1 : 0;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_set_clock_freq(void *self, UINTN id, uint32_t freq, uint32_t match, uint32_t *res)
{
    assert(self == &g_clock && id == 104 && match == 3);
    g.clock_se6_hz = freq;
    g.clock_se6_started = true;
    if (res) *res = freq;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_get_clock_freq(void *self, UINTN id, uint32_t *hz)
{
    assert(self == &g_clock && id == 104);
    if (!g.clock_se6_started)
        return EFI_NOT_STARTED;
    *hz = g.clock_se6_hz;
    return EFI_SUCCESS;
}

/* Mock RPMh & CmdDb protocols */
static EFI_STATUS EFIAPI mock_valid_drv(uint32_t drv_id, uint8_t *valid)
{
    assert(drv_id == 2);
    *valid = g.rpmh_drv_valid ? 1 : 0;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_create_handle(uint32_t drv_id, const char *name, void **handle)
{
    assert(drv_id == 2 && name != NULL);
    ++g.handles_open;
    *handle = (void *)(uintptr_t)(0x1000u + g.handles_open);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_delete_handle(void *handle)
{
    assert(handle != NULL && g.handles_open > 0);
    if (g.fail_delete_handle)
        return EFI_DEVICE_ERROR;
    --g.handles_open;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_find_resource(uint32_t address, void **resource)
{
    for (unsigned i = 0; i < 6; ++i) {
        if (g.res[i].address == address) {
            if (g.bad_res_addr && i == 0)
                g.res[i].address ^= 4;
            *resource = &g.res[i];
            return EFI_SUCCESS;
        }
    }
    *resource = NULL;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_issue(void *handle, uint32_t set, uint8_t completion,
                                    uint32_t address, uint32_t data, uint32_t *req_id)
{
    assert(handle != NULL && set == 0 && completion == 1);
    assert(g.vote_log_count < 32);
    unsigned idx = g.vote_log_count++;
    g.vote_log_addr[idx] = address;
    g.vote_log_val[idx] = data;
    if (g.fail_vote_at > 0 && (int)(idx + 1) == g.fail_vote_at)
        return EFI_DEVICE_ERROR;
    *req_id = idx + 1;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_churn(void *handle, uint32_t req_id)
{
    assert(handle != NULL && req_id > 0);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_cmddb_addr(void *self, const char *name, uint32_t *addr)
{
    assert(self == &g_db);
    if (strcmp(name, "ldob11") == 0) { *addr = L11B_BASE; return EFI_SUCCESS; }
    if (strcmp(name, "ldob14") == 0) { *addr = L14B_BASE; return EFI_SUCCESS; }
    return EFI_NOT_FOUND;
}

/* Mock UEFI File System / Boot Services / Timer */
static bool path_is_fw(const CHAR16 *p)
{
    static const CHAR16 want[] = POGO_UEFI_FW_ESP_PATH;
    size_t n = 0;
    while (p[n] && want[n] && p[n] == want[n]) ++n;
    return p[n] == 0 && want[n] == 0;
}

static EFI_STATUS mock_open_file(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out,
                                 CHAR16 *path, UINT64 mode, UINT64 attr)
{
    assert(self == &g.root && mode == EFI_FILE_MODE_READ && attr == 0);
    if (!g.active_vol || !g.active_vol->has_fw || !path_is_fw(path))
        return EFI_NOT_FOUND;
    g.file_pos = 0;
    *out = &g.file;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_close_file(EFI_FILE_PROTOCOL *self)
{
    (void)self;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_get_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buf)
{
    assert(self == &g.file && guid_eq(guid, &gEfiFileInfoGuid));
    EFI_FILE_INFO *info = buf;
    info->Attribute = g.active_vol->fw_is_dir ? EFI_FILE_DIRECTORY : 0;
    info->FileSize = g.active_vol->fw_size;
    *size = sizeof *info;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_read_file(EFI_FILE_PROTOCOL *self, UINTN *size, void *buf)
{
    assert(self == &g.file && g.active_vol && g.active_vol->fw_data);
    size_t remain = g.active_vol->fw_size - g.file_pos;
    size_t take = *size < remain ? *size : remain;
    if (take > 4096) take = 4096; /* Exercise multi-chunk read loop. */
    memcpy(buf, g.active_vol->fw_data + g.file_pos, take);
    g.file_pos += take;
    *size = take;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_open_vol(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self, EFI_FILE_PROTOCOL **root)
{
    assert(self == &g.fs);
    *root = &g.root;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_stall(UINTN us)
{
    g.us += g.slow_prepare ? 500000u : us;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_handle_protocol(EFI_HANDLE h, EFI_GUID *guid, void **out)
{
    struct mock_volume *v = h;
    if (v != &g.vol_ram && v != &g.vol_esp)
        return EFI_NOT_FOUND;
    if (guid_eq(guid, &gEfiPartitionInfoProtocolGuid)) {
        *out = &v->part;
        return EFI_SUCCESS;
    }
    if (guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid)) {
        g.active_vol = v;
        *out = &g.fs;
        return EFI_SUCCESS;
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS mock_locate_handles(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid,
                                      void *key, UINTN *count, EFI_HANDLE **out)
{
    assert(type == ByProtocol && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid) && !key);
    EFI_HANDLE *copy = malloc(sizeof g.handles);
    assert(copy);
    ++g.allocs_live;
    memcpy(copy, g.handles, sizeof g.handles);
    *count = 2;
    *out = copy;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_allocate_pool(EFI_MEMORY_TYPE type, UINTN size, void **buf)
{
    assert(type == EfiBootServicesData && size > 0);
    *buf = malloc(size);
    assert(*buf);
    ++g.allocs_live;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_free_pool(void *buf)
{
    assert(buf && g.allocs_live > 0);
    --g.allocs_live;
    free(buf);
    return EFI_SUCCESS;
}

static EFI_STATUS mock_locate_protocol(EFI_GUID *guid, void *reg, void **out)
{
    assert(reg == NULL);
    if (guid_eq(guid, &kClockGuid) && g.clock_present) { *out = &g_clock; return EFI_SUCCESS; }
    if (guid_eq(guid, &kRpmhGuid) && g.rpmh_present)   { *out = &g_rpmh; return EFI_SUCCESS; }
    if (guid_eq(guid, &kDbGuid) && g.cmddb_present)    { *out = &g_db; return EFI_SUCCESS; }
    return EFI_NOT_FOUND;
}

static EFI_STATUS mock_create_event_ex(UINT32 type, EFI_TPL tpl, EFI_EVENT_NOTIFY fn,
                                       const void *ctx, const EFI_GUID *group, EFI_EVENT *ev)
{
    assert(type == EVT_NOTIFY_SIGNAL && tpl == TPL_NOTIFY && guid_eq(group, &gEfiEventExitBootServicesGuid));
    g.ebs_cb = fn;
    g.ebs_ctx = (void *)ctx;
    ++g.ebs_created;
    *ev = (EFI_EVENT)(uintptr_t)(0x2000u + g.ebs_created);
    return EFI_SUCCESS;
}

static EFI_STATUS mock_close_event(EFI_EVENT ev)
{
    assert(ev != NULL);
    g.ebs_cb = NULL;
    g.ebs_ctx = NULL;
    ++g.ebs_closed;
    return EFI_SUCCESS;
}

UINT64 GetPerformanceCounter(void) { return g.us; }
UINT64 GetTimeInNanoSecond(UINT64 ticks) { return ticks * 1000u; }

static EFI_STATUS mock_read_con(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in, EFI_INPUT_KEY *key)
{
    (void)in;
    if (++g.con_reads != g.con_at)
        return EFI_NOT_READY;
    *key = g.con_key;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL g_con = {mock_read_con};
static EFI_SYSTEM_TABLE g_st = {.ConIn = &g_con};
static EFI_BOOT_SERVICES g_bs = {
    .RaiseTPL = mock_raise_tpl,
    .RestoreTPL = mock_restore_tpl,
    .Stall = mock_stall,
    .HandleProtocol = mock_handle_protocol,
    .LocateHandleBuffer = mock_locate_handles,
    .FreePool = mock_free_pool,
    .LocateProtocol = mock_locate_protocol,
    .AllocatePool = mock_allocate_pool,
    .CreateEventEx = mock_create_event_ex,
    .CloseEvent = mock_close_event
};
EFI_SYSTEM_TABLE *gST = &g_st;
EFI_BOOT_SERVICES *gBS = &g_bs;

static void reset_hw(void)
{
    memset(&g, 0, sizeof g);
    g.se[FW / 4] = 0x301;
    g.se[TX_HW / 4] = g.se[RX_HW / 4] = (32u << 24) | (DEPTH << 16);
    g.se[IOS / 4] = 3;
    for (unsigned pin = 0; pin <= RESET; ++pin)
        g.tlmm[pin][CTL] = 0x2842u | (1u << 11);
    g.tlmm[IRQ][IRQ_CFG] = 0x104;
    g.tlmm[HALL][IO] = 1;

    memcpy(g.image + HEADER, "NANO IC", 7);
    unsigned s = 0;
    for (unsigned i = 0; i < CODE_BYTES; ++i) {
        g.image[CODE + i] = (uint8_t)(i * 7 + 3);
        s += g.image[CODE + i];
    }
    for (unsigned i = 0; i < 4; ++i) {
        g.image[HEADER + 48 + i] = (uint8_t)(CODE_BYTES >> (8 * i));
        g.image[HEADER + 52 + i] = (uint8_t)(s >> (8 * i));
    }

    g.clock_present = true;
    g.clock_se6_started = false; /* Exercise EFI_NOT_STARTED -> SetClockFreqHz(19.2MHz). */
    g.clock_se6_hz = 0;
    g.fail_enable_clock = -1;
    g.fail_disable_clock = -1;

    g.rpmh_present = true;
    g.cmddb_present = true;
    g.rpmh_drv_valid = true;

    static const uint32_t addrs[6] = {
        L11B_BASE + 8, L11B_BASE + 0, L11B_BASE + 4,
        L14B_BASE + 8, L14B_BASE + 0, L14B_BASE + 4
    };
    for (unsigned i = 0; i < 6; ++i) {
        g.res[i].address = addrs[i];
        g.drv[i].drv = 2;
        g.drv[i].local[0].valid = (i == 1) ? 1 : 0;
        g.drv[i].local[0].data = (i == 1) ? 1500u : 0u; /* Prior consumer vote preserved & restored. */
        g.res[i].votes = &g.drv[i];
    }

    memset(&g.vol_ram.part, 0, sizeof g.vol_ram.part);
    g.vol_ram.part.Type = PARTITION_TYPE_MBR;
    memset(&g.vol_esp.part, 0, sizeof g.vol_esp.part);
    g.vol_esp.part.Type = PARTITION_TYPE_GPT;
    g.vol_esp.part.System = 1;
    g.vol_esp.has_fw = true;
    g.vol_esp.fw_size = sizeof g.image;
    g.vol_esp.fw_data = g.image;
    g.handles[0] = &g.vol_ram;
    g.handles[1] = &g.vol_esp;
    g.root.Open = mock_open_file;
    g.root.Close = mock_close_file;
    g.file.Close = mock_close_file;
    g.file.GetInfo = mock_get_info;
    g.file.Read = mock_read_file;
    g.fs.OpenVolume = mock_open_vol;

    g_clock = (mock_clock_protocol){
        .version = 0x1000b,
        .get_clock_id = mock_get_clock_id,
        .enable_clock = mock_enable_clock,
        .disable_clock = mock_disable_clock,
        .is_clock_enabled = mock_is_clock_enabled,
        .is_clock_on = mock_is_clock_on,
        .set_clock_freq_hz = mock_set_clock_freq,
        .get_clock_freq_hz = mock_get_clock_freq
    };
    g_rpmh = (mock_rpmh_protocol){
        .revision = 0x10001,
        .valid_drv = mock_valid_drv,
        .create_handle = mock_create_handle,
        .delete_handle = mock_delete_handle,
        .find_resource = mock_find_resource,
        .churn_request = mock_churn,
        .issue_command = mock_issue
    };
    g_db = (mock_cmddb_protocol){
        .revision = 0x10000,
        .address = mock_cmddb_addr
    };
}

static void add_frame(int attach, uint8_t key1, uint8_t key2)
{
    uint8_t *f = g.frames[g.frame_in++];
    memset(f, 0, FRAME);
    f[0] = 0x57;
    f[1] = (uint8_t)g.frame_in;
    f[2] = 0x39;
    unsigned at = 3;
    if (attach >= 0) {
        f[at] = 0x22; f[at + 2] = 0x38; f[at + 3] = 0x80; f[at + 4] = 0xa2;
        f[at + 9] = (uint8_t)attach;
        at += 16;
    }
    if (attach != 0) {
        f[at] = 5; f[at + 3] = key1; f[at + 4] = key2;
    }
    f[FRAME - 1] = byte_sum(f + 2, FRAME - 3);
    g.tlmm[IRQ][LATCH] = 1;
}

static EFI_STATUS run_test_picker(struct pogo_sm8750_backend *b, enum picker_action *action)
{
    static uint8_t pixels[320 * 232 * 4];
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {320, 232, PixelBlueGreenRedReserved8BitPerColor, 320};
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, (uintptr_t)pixels, sizeof pixels};
    EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {&mode};
    return uefi_picker_run_with_sm8750(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                       3000, action, b);
}

static void test_happy_path_and_ebs(void)
{
    reset_hw();
    struct pogo_uefi_session s = {0};
    /* Pass RAM disk as preferred volume: should automatically locate firmware on GPT ESP. */
    assert(pogo_uefi_session_prepare(&s, &g.vol_ram) == POGO_UEFI_PREP_READY);
    assert(g.allocs_live == 0 && g.clock_se6_hz == 19200000 && g.running && g.blocks == 2);
    assert(g.handles_open == 1 && g.vote_log_count == 6);
    /* Verify rail bring-up order: L11B mode/mV/en, then L14B mode/mV/en. */
    assert(g.vote_log_addr[0] == L11B_BASE + 8 && g.vote_log_val[0] == 7);
    assert(g.vote_log_addr[1] == L11B_BASE + 0 && g.vote_log_val[1] == 1800);
    assert(g.vote_log_addr[2] == L11B_BASE + 4 && g.vote_log_val[2] == 1);
    assert(g.vote_log_addr[3] == L14B_BASE + 8 && g.vote_log_val[3] == 7);
    assert(g.vote_log_addr[4] == L14B_BASE + 0 && g.vote_log_val[4] == 3296);
    assert(g.vote_log_addr[5] == L14B_BASE + 4 && g.vote_log_val[5] == 1);

    /* Right + Enter from Pogo cover selects Android. */
    add_frame(1, 0x4f, 0x28);
    enum picker_action action = PICKER_NO_ACTION;
    assert(run_test_picker(&s.backend, &action) == EFI_SUCCESS && action == PICKER_BOOT_ANDROID);
    assert(s.backend.state == POGO_SM8750_STOPPED && g.handles_open == 0 && g.power_off == 1);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] == 0);
    /* Verify reverse restore order: L14B en/mV/mode, then L11B en/mV(1500 preserved!)/mode. */
    assert(g.vote_log_count == 12);
    assert(g.vote_log_addr[6] == L14B_BASE + 4 && g.vote_log_val[6] == 0);
    assert(g.vote_log_addr[10] == L11B_BASE + 0 && g.vote_log_val[10] == 1500);
    assert(g.vote_log_addr[11] == L11B_BASE + 8 && g.vote_log_val[11] == 0);

    /* Re-entering the picker (e.g. after Tools) works at 32 MHz too, reusing the single EBS event. */
    g.clock_se6_started = true;
    g.clock_se6_hz = 32000000;
    g.running = false;
    g.rom_state = 0;
    g.loaded = 0;
    g.blocks = 0;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_READY);
    assert(g.ebs_created == 1 && g.allocs_live == 0);
    assert(pogo_uefi_session_stop(&s));

    /* ExitBootServices notification seals cleanly without touching MMIO or Boot Services. */
    assert(g.ebs_cb != NULL);
    g.ebs_cb(s.ebs_event, g.ebs_ctx);
    assert(s.ebs_sealed && s.backend.sealed);
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
}

static void test_graceful_fallbacks(void)
{
    struct pogo_uefi_session s;

    /* Missing protocols / bad revisions -> ConIn-only fallback with zero leaked resources. */
    for (unsigned c = 0; c < 8; ++c) {
        reset_hw();
        memset(&s, 0, sizeof s);
        switch (c) {
        case 0: g.clock_present = false; break;
        case 1: g_clock.version = 0x10009; break;
        case 2: g.rpmh_present = false; break;
        case 3: g.cmddb_present = false; break;
        case 4: g.rpmh_drv_valid = false; break;
        case 5: g.clock_se6_started = true; g.clock_se6_hz = 50000000; break;
        case 6: g.bad_res_addr = true; break;
        case 7: g.vol_esp.has_fw = false; break;
        }
        assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
        assert(g.allocs_live == 0 && g.handles_open == 0);
        for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
            assert(g.clock_refs[i] == 0);
        pogo_uefi_session_shutdown(&s);
        assert(g.ebs_closed == 1);
    }

    /* Corrupt firmware checksum -> fallback, zero hardware touched. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.image[CODE] ^= 0xff;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
    assert(g.allocs_live == 0 && g.vote_log_count == 0);
    pogo_uefi_session_shutdown(&s);

    /* Partial clock claim failure rolls back earlier acquired clocks cleanly. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.fail_enable_clock = 3;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
    assert(g.allocs_live == 0);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] == 0);
    pogo_uefi_session_shutdown(&s);

    /* Partial rail vote failure restores earlier votes in reverse and releases clocks. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.fail_vote_at = 4;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
    assert(g.allocs_live == 0 && g.handles_open == 0 && g.vote_log_count == 8);
    assert(g.vote_log_addr[4] == L14B_BASE + 8 && g.vote_log_val[4] == 0);
    assert(g.vote_log_addr[6] == L11B_BASE + 0 && g.vote_log_val[6] == 1500);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] == 0);
    pogo_uefi_session_shutdown(&s);

    /* ROM NACK (no MCU response) -> stops cleanly and falls back to ConIn. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.nack_rom = true;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
    assert(g.allocs_live == 0 && g.handles_open == 0);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] == 0);
    pogo_uefi_session_shutdown(&s);

    /* Bounded prepare timeout -> stops cleanly without stalling boot. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.slow_prepare = true;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_FALLBACK);
    assert(strcmp(s.reason, "prepare-timeout") == 0 && g.allocs_live == 0 && g.handles_open == 0);
    pogo_uefi_session_shutdown(&s);

    /* Sticky STOP_FAILED blocks subsequent prepare attempts. */
    reset_hw();
    memset(&s, 0, sizeof s);
    g.nack_rom = true;
    g.fail_delete_handle = true;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_STOP_FAILED);
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_STOP_FAILED);
    pogo_uefi_session_shutdown(&s);
}

/* A READY session whose runtime frame read fails softly must end degraded:
 * the picker keeps its action with no fixed wait (the UniXNU side logs the
 * terms and boots, drawing no notice), the containment is complete and a
 * re-prepare is allowed. A hard containment failure still blocks (its notice
 * names the term). */
static void test_stop_terms(void)
{
    struct pogo_uefi_session s = {0};
    enum picker_action action;
    uint64_t t0;

    reset_hw();
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_READY);
    g.nack_runtime = true;
    g.tx_residue = true;
    add_frame(1, 0, 0);
    t0 = g.us;
    assert(run_test_picker(&s.backend, &action) == EFI_SUCCESS && action == PICKER_BOOT_MACOS);
    /* Quiet degraded stop: the stop adds no fixed wait (no 3 s notice stall)
     * - only the picker's own 3 s countdown and the containment. */
    assert(g.us - t0 < 4000000);
    assert(s.backend.state == POGO_SM8750_STOPPED && s.backend.degraded);
    assert(s.backend.stop_terms && !(s.backend.stop_terms & POGO_STOP_HARD));
    assert(g.running && g.power_on == 0);
    /* Containment trace: MCU in reset, rails/pins/IRQ/clocks restored. */
    assert(!(g.tlmm[SLEEP][IO] & 2) && !(g.tlmm[RESET][IO] & 2));
    assert(g.handles_open == 0);
    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i)
        assert(g.clock_refs[i] == 0);
    assert(g.tlmm[SDA][CTL] == (0x2842u | (1u << 11)));
    assert(g.tlmm[SCL][CTL] == (0x2842u | (1u << 11)));
    assert(g.tlmm[STATUS][CTL] == (0x2842u | (1u << 11)));
    assert(g.tlmm[IRQ][CTL] == (0x2842u | (1u << 11)));
    assert(g.tlmm[IRQ][IRQ_CFG] == 0x104 && !g.tlmm[IRQ][LATCH]);
    /* Session level: stop-degraded reason, terms accessor, re-prepare. */
    assert(pogo_uefi_session_stop(&s) && strcmp(s.reason, "stop-degraded") == 0);
    assert(pogo_uefi_session_stop_terms(&s) == s.backend.stop_terms);
    /* Re-prepare on a degraded (STOPPED) session: clear the injected fault
     * and the residue the mock kept, then a fresh session must come READY. */
    g.nack_runtime = false;
    g.tx_residue = false;
    g.tx_words = 0;
    g.held = false;
    g.running = false;
    g.rom_state = 0;
    g.loaded = 0;
    g.blocks = 0;
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_READY);
    assert(pogo_uefi_session_stop(&s));

    /* Hard containment failure (RPMh handle delete fails): picker refuses,
     * the UniXNU side stages its blocking notice naming the term. */
    reset_hw();
    memset(&s, 0, sizeof s);
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_READY);
    g.fail_delete_handle = true;
    assert(run_test_picker(&s.backend, &action) == EFI_DEVICE_ERROR && action == PICKER_NO_ACTION);
    assert(s.backend.state == POGO_SM8750_STOP_FAILED);
    assert((s.backend.stop_terms & POGO_STOP_HARD_RAILS) && !s.backend.degraded);
    assert(!pogo_uefi_session_stop(&s) && strcmp(s.reason, "stop-failed") == 0);
    assert(pogo_uefi_session_prepare(&s, &g.vol_esp) == POGO_UEFI_PREP_STOP_FAILED);
    assert(strcmp(s.reason, "prior-stop-failed") == 0);
    pogo_uefi_session_shutdown(&s);
}

int main(void)
{
    test_happy_path_and_ebs();
    test_graceful_fallbacks();
    test_stop_terms();
    puts("PASS: UEFI SM8750 Pogo platform protocols, ESP firmware load, bring-up, fallbacks and EBS teardown");
    return 0;
}
