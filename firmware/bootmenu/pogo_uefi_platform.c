/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_uefi_platform.h"

#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

/* Qualcomm UEFI protocol ABIs validated against piano ClockDxe/RpmhDxe/CmdDbDxe
 * and Project-SunUEFI PianoPogoBoard.c (BSD-2-Clause-Patent). */
enum {
    CLOCK_PROTO_VERSION = 0x1000b,
    CLOCK_FREQ_HZ_EXACT = 3,
    RPMH_PROTO_REVISION = 0x10001,
    CMD_DB_PROTO_REVISION = 0x10000,
    RPMH_DRV_APPS = 2,
    RPMH_SET_ACTIVE = 0,
    RPMH_DRV_WALK_LIMIT = 16,
    CLK_19P2_MHZ = 19200000,
    CLK_32_MHZ = 32000000,
    PREPARE_STALL_STEP_US = 1000
};

typedef struct {
    uint64_t version;
    EFI_STATUS (EFIAPI *get_clock_id)(void *self, const char *name, UINTN *clock_id);
    EFI_STATUS (EFIAPI *enable_clock)(void *self, UINTN clock_id);
    EFI_STATUS (EFIAPI *disable_clock)(void *self, UINTN clock_id);
    EFI_STATUS (EFIAPI *is_clock_enabled)(void *self, UINTN clock_id, uint8_t *enabled);
    EFI_STATUS (EFIAPI *is_clock_on)(void *self, UINTN clock_id, uint8_t *on);
    EFI_STATUS (EFIAPI *set_clock_freq_hz)(void *self, UINTN clock_id, uint32_t freq,
                                           uint32_t match, uint32_t *result_freq);
    EFI_STATUS (EFIAPI *get_clock_freq_hz)(void *self, UINTN clock_id, uint32_t *freq_hz);
} qcom_clock_protocol;

typedef struct {
    uint64_t revision;
    void *init;
    EFI_STATUS (EFIAPI *valid_drv)(uint32_t drv_id, uint8_t *valid);
    void *tcs_commands;
    void *create_internal;
    void *create_explicit;
    EFI_STATUS (EFIAPI *create_handle)(uint32_t drv_id, const char *client_name, void **handle);
    void *invalidate;
    void *register_callback;
    EFI_STATUS (EFIAPI *delete_handle)(void *handle);
    EFI_STATUS (EFIAPI *find_resource)(uint32_t address, void **resource);
    EFI_STATUS (EFIAPI *churn_request)(void *handle, uint32_t req_id);
    void *unused[7];
    EFI_STATUS (EFIAPI *issue_command)(void *handle, uint32_t set, uint8_t completion,
                                       uint32_t address, uint32_t data, uint32_t *req_id);
} qcom_rpmh_protocol;

typedef struct {
    uint64_t revision;
    void *query;
    EFI_STATUS (EFIAPI *address)(void *self, const char *name, uint32_t *addr);
} qcom_cmd_db_protocol;

typedef struct {
    uint32_t data;
    uint8_t valid;
    uint8_t reserved[3];
    uint32_t dirty;
} qcom_rpmh_vote;

typedef struct qcom_rpmh_drv {
    uint32_t drv;
    uint32_t state;
    uint32_t priority;
    qcom_rpmh_vote at_rpmh;
    qcom_rpmh_vote local[3];
    struct qcom_rpmh_drv *next;
} qcom_rpmh_drv;

typedef struct {
    uint32_t address;
    qcom_rpmh_drv *votes;
    void *pdc_votes;
} qcom_rpmh_resource;

_Static_assert(offsetof(qcom_clock_protocol, get_clock_freq_hz) == 7 * sizeof(void *),
               "EFI_CLOCK_PROTOCOL ABI");
_Static_assert(offsetof(qcom_rpmh_protocol, issue_command) == 19 * sizeof(void *),
               "RPMh IssueCommand ABI");
_Static_assert(offsetof(qcom_rpmh_drv, local) == 0x18 &&
               offsetof(qcom_rpmh_drv, next) == 0x40,
               "RPMh DRV vote ABI");

static const char *const clock_names[POGO_UEFI_CLOCK_COUNT] = {
    "gcc_qupv3_wrap_1_m_ahb_clk",
    "gcc_qupv3_wrap_1_s_ahb_clk",
    "gcc_qupv3_wrap1_core_2x_clk",
    "gcc_qupv3_wrap1_core_clk",
    "gcc_qupv3_wrap1_s6_clk"
};

static void zero_bytes(void *ptr, size_t bytes)
{
    uint8_t *p = ptr;
    for (size_t i = 0; i < bytes; ++i)
        p[i] = 0;
}

static uint32_t uefi_read32(void *context, uintptr_t address)
{
    (void)context;
    return MmioRead32((UINTN)address);
}

static void uefi_write32(void *context, uintptr_t address, uint32_t value)
{
    (void)context;
    (void)MmioWrite32((UINTN)address, value);
    MemoryFence();
}

static uint64_t uefi_now_us(void *context)
{
    const struct pogo_uefi_platform_ctx *ctx = context;
    return GetTimeInNanoSecond(GetPerformanceCounter() - ctx->start_ticks) / 1000u;
}

static bool uefi_stall_us(void *context, unsigned us)
{
    (void)context;
    return gBS && gBS->Stall && gBS->Stall((UINTN)us) == EFI_SUCCESS;
}

static bool disable_held_clocks(struct pogo_uefi_platform_ctx *ctx)
{
    qcom_clock_protocol *clock = ctx->clock;
    bool ok = true;
    if (!clock)
        return ctx->clock_held == 0;
    for (unsigned i = POGO_UEFI_CLOCK_COUNT; i > 0; --i) {
        uint32_t bit = 1u << (i - 1);
        if (!(ctx->clock_held & bit))
            continue;
        if (clock->disable_clock(clock, ctx->clock_ids[i - 1]) == EFI_SUCCESS)
            ctx->clock_held &= ~bit;
        else
            ok = false;
    }
    return ok && ctx->clock_held == 0;
}

static bool uefi_claim(void *context)
{
    struct pogo_uefi_platform_ctx *ctx = context;
    qcom_clock_protocol *clock = ctx->clock;
    if (!clock || ctx->clock_held != 0 || ctx->power_handle != NULL)
        return false;

    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i) {
        uint8_t enabled = 0, on = 0;
        if (clock->is_clock_enabled(clock, ctx->clock_ids[i], &enabled) != EFI_SUCCESS)
            goto fail;
        if (!enabled && i == POGO_UEFI_CLOCK_COUNT - 1) {
            uint32_t hz = 0;
            EFI_STATUS rate = clock->get_clock_freq_hz(clock, ctx->clock_ids[i], &hz);
            if (rate == EFI_NOT_STARTED) {
                if (clock->set_clock_freq_hz(clock, ctx->clock_ids[i], CLK_19P2_MHZ,
                                             CLOCK_FREQ_HZ_EXACT, &hz) != EFI_SUCCESS)
                    goto fail;
            } else if (rate != EFI_SUCCESS) {
                goto fail;
            }
        }
        if (clock->enable_clock(clock, ctx->clock_ids[i]) != EFI_SUCCESS)
            goto fail;
        ctx->clock_held |= 1u << i;
        if (clock->is_clock_on(clock, ctx->clock_ids[i], &on) != EFI_SUCCESS || !on)
            goto fail;
    }

    uint32_t hz = 0;
    if (clock->get_clock_freq_hz(clock, ctx->clock_ids[POGO_UEFI_CLOCK_COUNT - 1], &hz) != EFI_SUCCESS ||
        hz != ctx->source_hz)
        goto fail;
    return true;

fail:
    (void)disable_held_clocks(ctx);
    return false;
}

static bool rpmh_vote(struct pogo_uefi_platform_ctx *ctx, uint32_t address, uint32_t value)
{
    qcom_rpmh_protocol *rpmh = ctx->rpmh;
    uint32_t req_id = 0;
    if (!rpmh || !ctx->power_handle)
        return false;
    if (rpmh->issue_command(ctx->power_handle, RPMH_SET_ACTIVE, 1, address, value, &req_id) != EFI_SUCCESS)
        return false;
    return rpmh->churn_request(ctx->power_handle, req_id) == EFI_SUCCESS;
}

static bool uefi_enable_rails(void *context)
{
    struct pogo_uefi_platform_ctx *ctx = context;
    qcom_rpmh_protocol *rpmh = ctx->rpmh;
    if (!rpmh || ctx->power_handle != NULL || ctx->vote_count != POGO_UEFI_RAIL_VOTES)
        return false;

    void *handle = NULL;
    if (rpmh->create_handle(RPMH_DRV_APPS, "UniXNU Pogo", &handle) != EFI_SUCCESS || !handle)
        return false;
    ctx->power_handle = handle;

    for (unsigned i = 0; i < ctx->vote_count; ++i) {
        ctx->votes[i].changed = true;
        if (!rpmh_vote(ctx, ctx->votes[i].address, ctx->votes[i].after))
            return false;
    }
    return true;
}

static bool uefi_restore_rails(void *context)
{
    struct pogo_uefi_platform_ctx *ctx = context;
    qcom_rpmh_protocol *rpmh = ctx->rpmh;
    bool ok = true;

    if (!ctx->power_handle) {
        for (unsigned i = 0; i < ctx->vote_count; ++i) {
            if (ctx->votes[i].changed)
                return false;
        }
        return true;
    }

    for (unsigned i = ctx->vote_count; i > 0; --i) {
        struct pogo_uefi_vote *v = &ctx->votes[i - 1];
        if (!v->changed)
            continue;
        if (rpmh_vote(ctx, v->address, v->before))
            v->changed = false;
        else
            ok = false;
    }

    if (ok) {
        if (rpmh->delete_handle(ctx->power_handle) == EFI_SUCCESS)
            ctx->power_handle = NULL;
        else
            ok = false;
    }
    return ok;
}

static bool uefi_release(void *context)
{
    struct pogo_uefi_platform_ctx *ctx = context;
    bool clocks_ok = disable_held_clocks(ctx);
    return clocks_ok && ctx->power_handle == NULL;
}

static const struct pogo_sm8750_platform uefi_platform_ops = {
    uefi_read32,
    uefi_write32,
    uefi_now_us,
    uefi_stall_us,
    uefi_claim,
    uefi_enable_rails,
    uefi_restore_rails,
    uefi_release
};

static bool load_firmware_from_volume(EFI_HANDLE volume, uint8_t **data, size_t *bytes)
{
    static const CHAR16 fw_path[] = POGO_UEFI_FW_ESP_PATH;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
    union {
        EFI_FILE_INFO info;
        uint8_t buffer[SIZE_OF_EFI_FILE_INFO + 256 * sizeof(CHAR16)];
    } meta;
    UINTN info_size = sizeof meta;

    if (!volume || !gBS || !gBS->HandleProtocol || !gBS->AllocatePool || !gBS->FreePool)
        return false;
    if (gBS->HandleProtocol(volume, &gEfiSimpleFileSystemProtocolGuid, (void **)&fs) != EFI_SUCCESS ||
        !fs || !fs->OpenVolume || fs->OpenVolume(fs, &root) != EFI_SUCCESS || !root)
        return false;

    EFI_STATUS status = root->Open(root, &file, (CHAR16 *)fw_path, EFI_FILE_MODE_READ, 0);
    root->Close(root);
    if (status != EFI_SUCCESS || !file)
        return false;

    status = file->GetInfo(file, &gEfiFileInfoGuid, &info_size, &meta);
    if (status != EFI_SUCCESS || info_size < SIZE_OF_EFI_FILE_INFO ||
        (meta.info.Attribute & EFI_FILE_DIRECTORY) != 0 ||
        meta.info.FileSize < POGO_UEFI_FW_MIN_BYTES ||
        meta.info.FileSize > POGO_UEFI_FW_MAX_BYTES) {
        file->Close(file);
        return false;
    }

    size_t total = (size_t)meta.info.FileSize;
    void *raw = NULL;
    if (gBS->AllocatePool(EfiBootServicesData, (UINTN)total, &raw) != EFI_SUCCESS || !raw) {
        file->Close(file);
        return false;
    }

    uint8_t *buf = raw;
    size_t got = 0;
    while (got < total) {
        UINTN chunk = (UINTN)(total - got);
        if (!file->Read || file->Read(file, &chunk, buf + got) != EFI_SUCCESS || chunk == 0 ||
            chunk > total - got) {
            file->Close(file);
            gBS->FreePool(raw);
            return false;
        }
        got += (size_t)chunk;
    }

    file->Close(file);
    *data = buf;
    *bytes = total;
    return true;
}

bool pogo_uefi_load_firmware(EFI_HANDLE preferred_volume, uint8_t **data, size_t *bytes)
{
    if (!data || !bytes)
        return false;
    *data = NULL;
    *bytes = 0;

    if (preferred_volume && load_firmware_from_volume(preferred_volume, data, bytes))
        return true;

    if (!gBS || !gBS->LocateHandleBuffer || !gBS->HandleProtocol || !gBS->FreePool)
        return false;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    if (gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL,
                                &count, &handles) != EFI_SUCCESS || !handles)
        return false;

    bool found = false;
    for (UINTN i = 0; i < count && !found; ++i) {
        if (handles[i] == preferred_volume)
            continue;
        EFI_PARTITION_INFO_PROTOCOL *part = NULL;
        if (gBS->HandleProtocol(handles[i], &gEfiPartitionInfoProtocolGuid, (void **)&part) != EFI_SUCCESS ||
            !part || part->Type != PARTITION_TYPE_GPT || part->System != 1)
            continue;
        found = load_firmware_from_volume(handles[i], data, bytes);
    }

    gBS->FreePool(handles);
    return found;
}

static bool probe_platform(struct pogo_uefi_platform_ctx *ctx, const char **reason)
{
    EFI_GUID clock_guid = {0x241afae6u, 0x885fu, 0x4f6cu, {0xa7, 0xea, 0xc2, 0x8e, 0xab, 0x79, 0xc3, 0xe5}};
    EFI_GUID rpmh_guid  = {0xe1d0b573u, 0xf29fu, 0x495du, {0x93, 0x52, 0xca, 0x0d, 0xd4, 0x2a, 0x0a, 0x74}};
    EFI_GUID db_guid    = {0x1c34f691u, 0xd33du, 0x4e14u, {0xb8, 0xf8, 0x32, 0xc6, 0xc0, 0x29, 0xe9, 0x5b}};

    qcom_clock_protocol *clock = NULL;
    qcom_rpmh_protocol *rpmh = NULL;
    qcom_cmd_db_protocol *db = NULL;

    if (gBS->LocateProtocol(&clock_guid, NULL, (void **)&clock) != EFI_SUCCESS ||
        !clock || clock->version != CLOCK_PROTO_VERSION ||
        !clock->get_clock_id || !clock->enable_clock || !clock->disable_clock ||
        !clock->is_clock_enabled || !clock->is_clock_on ||
        !clock->set_clock_freq_hz || !clock->get_clock_freq_hz) {
        *reason = "no-clock-proto";
        return false;
    }

    if (gBS->LocateProtocol(&rpmh_guid, NULL, (void **)&rpmh) != EFI_SUCCESS ||
        !rpmh || rpmh->revision != RPMH_PROTO_REVISION ||
        !rpmh->valid_drv || !rpmh->create_handle || !rpmh->delete_handle ||
        !rpmh->find_resource || !rpmh->churn_request || !rpmh->issue_command) {
        *reason = "no-rpmh-proto";
        return false;
    }

    if (gBS->LocateProtocol(&db_guid, NULL, (void **)&db) != EFI_SUCCESS ||
        !db || db->revision != CMD_DB_PROTO_REVISION || !db->address) {
        *reason = "no-cmddb-proto";
        return false;
    }

    uint8_t valid = 0;
    if (rpmh->valid_drv(RPMH_DRV_APPS, &valid) != EFI_SUCCESS || !valid) {
        *reason = "rpmh-drv-invalid";
        return false;
    }

    for (unsigned i = 0; i < POGO_UEFI_CLOCK_COUNT; ++i) {
        if (clock->get_clock_id(clock, clock_names[i], &ctx->clock_ids[i]) != EFI_SUCCESS) {
            *reason = "clock-id";
            return false;
        }
    }

    uint8_t enabled = 0;
    uint32_t hz = 0;
    if (clock->is_clock_enabled(clock, ctx->clock_ids[POGO_UEFI_CLOCK_COUNT - 1], &enabled) != EFI_SUCCESS) {
        *reason = "clock-state";
        return false;
    }
    EFI_STATUS rate = clock->get_clock_freq_hz(clock, ctx->clock_ids[POGO_UEFI_CLOCK_COUNT - 1], &hz);
    if (rate == EFI_SUCCESS) {
        if (hz != CLK_19P2_MHZ && hz != CLK_32_MHZ) {
            *reason = "clock-rate";
            return false;
        }
        ctx->source_hz = hz;
    } else if (!enabled && rate == EFI_NOT_STARTED) {
        ctx->source_hz = CLK_19P2_MHZ;
    } else {
        *reason = "clock-rate";
        return false;
    }

    /* Order per rail: mode (+8) -> voltage (+0) -> enable (+4), L11B before L14B.
     * Reverse teardown then disables L14B before lowering its voltage/mode, then L11B. */
    static const struct {
        const char *name;
        uint32_t mv;
    } rails[2] = {
        {"ldob11", 1800},
        {"ldob14", 3296}
    };
    static const uint32_t reg_offsets[3] = {8, 0, 4};

    ctx->vote_count = 0;
    for (unsigned r = 0; r < 2; ++r) {
        uint32_t base = 0;
        if (db->address(db, rails[r].name, &base) != EFI_SUCCESS ||
            (base >> 16) != 4u || (base & 0xffu) != 0) {
            *reason = "cmddb-rail";
            return false;
        }
        const uint32_t wants[3] = {7u, rails[r].mv, 1u};
        for (unsigned j = 0; j < 3; ++j) {
            uint32_t addr = base + reg_offsets[j];
            uint32_t old = 0;
            void *res_ptr = NULL;
            if (rpmh->find_resource(addr, &res_ptr) != EFI_SUCCESS) {
                *reason = "rpmh-find";
                return false;
            }
            qcom_rpmh_resource *res = res_ptr;
            if (res) {
                if (res->address != addr) {
                    *reason = "rpmh-abi";
                    return false;
                }
                qcom_rpmh_drv *drv = res->votes;
                unsigned steps = 0;
                for (; drv && steps < RPMH_DRV_WALK_LIMIT; drv = drv->next, ++steps) {
                    if (drv->drv == RPMH_DRV_APPS)
                        break;
                }
                if (drv && steps == RPMH_DRV_WALK_LIMIT) {
                    *reason = "rpmh-abi";
                    return false;
                }
                if (drv && drv->local[0].valid)
                    old = drv->local[0].data;
            }
            struct pogo_uefi_vote *v = &ctx->votes[ctx->vote_count++];
            v->address = addr;
            v->before = old;
            v->after = old > wants[j] ? old : wants[j];
            v->changed = false;
        }
    }

    ctx->clock = clock;
    ctx->rpmh = rpmh;
    return true;
}

static void EFIAPI pogo_ebs_notify(EFI_EVENT event, void *context)
{
    (void)event;
    struct pogo_uefi_session *session = context;
    if (!session)
        return;
    session->ebs_sealed = true;
    (void)pogo_sm8750_exit_boot_services(&session->backend);
}

enum pogo_uefi_prep_status pogo_uefi_session_prepare(struct pogo_uefi_session *session,
                                                     EFI_HANDLE preferred_volume)
{
    if (!session)
        return POGO_UEFI_PREP_FALLBACK;
    if (session->ebs_sealed) {
        session->reason = "ebs-sealed";
        return POGO_UEFI_PREP_FALLBACK;
    }
    if (session->backend.state == POGO_SM8750_STOP_FAILED) {
        session->reason = "prior-stop-failed";
        return POGO_UEFI_PREP_STOP_FAILED;
    }
    if (!gBS || !gBS->LocateProtocol || !gBS->Stall || !gBS->AllocatePool || !gBS->FreePool) {
        session->reason = "boot-services";
        return POGO_UEFI_PREP_FALLBACK;
    }
    if (session->backend.state != POGO_SM8750_OFF && session->backend.state != POGO_SM8750_STOPPED) {
        if (!pogo_sm8750_stop(&session->backend)) {
            session->reason = "stop-failed";
            return POGO_UEFI_PREP_STOP_FAILED;
        }
    }
    /* When re-entering the picker after a prior stop, give the Pogo MCU rails time to discharge. */
    if (session->ebs_registered) {
        (void)gBS->Stall(150000);
    }

    zero_bytes(&session->backend, sizeof session->backend);
    zero_bytes(&session->ctx, sizeof session->ctx);
    session->reason = NULL;

    if (!session->ebs_registered) {
        if (!gBS->CreateEventEx ||
            gBS->CreateEventEx(EVT_NOTIFY_SIGNAL, TPL_NOTIFY, pogo_ebs_notify, session,
                               &gEfiEventExitBootServicesGuid, &session->ebs_event) != EFI_SUCCESS) {
            session->reason = "ebs-event";
            return POGO_UEFI_PREP_FALLBACK;
        }
        session->ebs_registered = true;
    }

    if (!probe_platform(&session->ctx, &session->reason))
        return POGO_UEFI_PREP_FALLBACK;

    uint8_t *fw_data = NULL;
    size_t fw_bytes = 0;
    if (!pogo_uefi_load_firmware(preferred_volume, &fw_data, &fw_bytes)) {
        session->reason = "firmware-missing";
        return POGO_UEFI_PREP_FALLBACK;
    }

    session->ctx.start_ticks = GetPerformanceCounter();
    if (!pogo_sm8750_begin(&session->backend, &uefi_platform_ops, &session->ctx,
                           session->ctx.source_hz, fw_data, fw_bytes)) {
        gBS->FreePool(fw_data);
        session->reason = "firmware-invalid";
        return POGO_UEFI_PREP_FALLBACK;
    }

    uint64_t prep_start = uefi_now_us(&session->ctx);
    while (session->backend.state == POGO_SM8750_PREPARING) {
        enum pogo_sm8750_state st = pogo_sm8750_step(&session->backend);
        if (st != POGO_SM8750_PREPARING)
            break;
        uint64_t now = uefi_now_us(&session->ctx);
        if (now - prep_start >= POGO_UEFI_PREPARE_TIMEOUT_US) {
            session->reason = "prepare-timeout";
            break;
        }
        uint64_t since = now - session->backend.phase_since;
        if (since < session->backend.delay_us) {
            uint64_t remain = session->backend.delay_us - since;
            UINTN step_us = remain > PREPARE_STALL_STEP_US ? PREPARE_STALL_STEP_US : (UINTN)remain;
            if (gBS->Stall(step_us) != EFI_SUCCESS) {
                session->reason = "stall-failed";
                break;
            }
        }
    }

    if (session->backend.state == POGO_SM8750_READY) {
        gBS->FreePool(fw_data);
        session->reason = "ready";
        return POGO_UEFI_PREP_READY;
    }

    if (!session->reason)
        session->reason = "unavailable";
    bool stopped = pogo_sm8750_stop(&session->backend);
    gBS->FreePool(fw_data);
    if (!stopped) {
        session->reason = "stop-failed";
        return POGO_UEFI_PREP_STOP_FAILED;
    }
    return POGO_UEFI_PREP_FALLBACK;
}

bool pogo_uefi_session_stop(struct pogo_uefi_session *session)
{
    if (!session)
        return true;
    bool stopped = pogo_sm8750_stop(&session->backend);
    if (!stopped) {
        session->reason = "stop-failed";
    } else if (session->backend.degraded) {
        session->reason = "stop-degraded";
    }
    return stopped;
}

uint32_t pogo_uefi_session_stop_terms(const struct pogo_uefi_session *session)
{
    return session ? session->backend.stop_terms : 0;
}

void pogo_uefi_session_shutdown(struct pogo_uefi_session *session)
{
    if (!session)
        return;
    if (!session->ebs_sealed)
        (void)pogo_sm8750_stop(&session->backend);
    if (session->ebs_registered && !session->ebs_sealed && gBS && gBS->CloseEvent) {
        (void)gBS->CloseEvent(session->ebs_event);
        session->ebs_event = NULL;
        session->ebs_registered = false;
    }
}
