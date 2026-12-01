/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_glue.h"
#include "uefi_picker_disk_detect.h"
#include "uefi_picker_record.h"
#include "pogo_uefi_kb.h"

#include <Guid/FileSystemInfo.h>
#include <Guid/FileInfo.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 320, H = 232, STRIDE = 332, GUARD = 16, MS = 1000000 };
enum { UP = 1, DOWN, RIGHT, LEFT, ESC = 0x17, VOLUME_UP = 0x80, VOLUME_DOWN };

struct scheduled_key {
    unsigned ms;
    EFI_INPUT_KEY key;
};

static const struct scheduled_key *keys;
static size_t key_count, key_index;
static uint64_t clock_ns;
static unsigned stalls, stall_delay_ms;
static EFI_STATUS input_error, stall_error;

EFI_GUID gEfiSimpleFileSystemProtocolGuid;
EFI_GUID gEfiFileInfoGuid;
EFI_GUID gEfiFileSystemInfoGuid;
EFI_GUID gEfiPartitionInfoProtocolGuid;
static const CHAR16 kernel[] = u"\\EFI\\UniXNU\\Payloads\\kernel";
static const CHAR16 tree[] = u"\\EFI\\UniXNU\\Payloads\\kernel.adt";
static const CHAR16 grub[] = u"\\EFI\\ubuntu\\grubaa64.efi";
static const CHAR16 shim[] = u"\\EFI\\ubuntu\\shimaa64.efi";
static const CHAR16 bootmgfw[] = u"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
enum { KERNEL = 1, ADT = 2, GRUB = 4, DIRECTORY = 8, EMPTY = 16, SHIM = 32, BOOTMGFW = 64 };
static const CHAR16 label_esp[] = u"ESP", label_data[] = u"DATA", label_mbr[] = u"esp-mbr";
struct mock_volume {
    EFI_PARTITION_INFO_PROTOCOL partition;
    unsigned files;
    const CHAR16 *label;
};
static struct mock_volume config_esp, secondary_esp, data_partition, mbr_esp;
static EFI_HANDLE volumes[] = {&data_partition, &mbr_esp, &secondary_esp, &config_esp};
static unsigned files_on_disk, closes, handle_buffer_releases;
static const CHAR16 *label_on_disk;
static EFI_STATUS locate_status;
static EFI_FILE_PROTOCOL root, file;
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;

static int path_equal(const CHAR16 *path, const CHAR16 *expected, size_t bytes)
{
    size_t length = 0;
    while (path[length])
        ++length;
    return (length + 1) * sizeof *path == bytes && memcmp(path, expected, bytes) == 0;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out, CHAR16 *path,
                            UINT64 mode, UINT64 attrs)
{
    assert(self == &root && mode == EFI_FILE_MODE_READ && attrs == 0);
    unsigned opened = 0;
    if (path_equal(path, kernel, sizeof kernel))
        opened = KERNEL;
    else if (path_equal(path, tree, sizeof tree))
        opened = ADT;
    else if (path_equal(path, grub, sizeof grub))
        opened = GRUB;
    else if (path_equal(path, shim, sizeof shim))
        opened = SHIM;
    else if (path_equal(path, bootmgfw, sizeof bootmgfw))
        opened = BOOTMGFW;
    if (!(opened & files_on_disk))
        return EFI_NOT_FOUND;
    *out = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *self)
{
    assert(self == &root || self == &file);
    ++closes;
    return EFI_SUCCESS;
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer)
{
    assert(self == &file && guid == &gEfiFileInfoGuid && *size >= sizeof(EFI_FILE_INFO));
    EFI_FILE_INFO *info = buffer;
    info->Attribute = files_on_disk & DIRECTORY ? EFI_FILE_DIRECTORY : 0;
    info->FileSize = files_on_disk & EMPTY ? 0 : 4096;
    *size = sizeof *info;
    return EFI_SUCCESS;
}

static size_t label_length(const CHAR16 *label)
{
    size_t length = 0;
    while (label[length])
        ++length;
    return length;
}

static EFI_STATUS root_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer)
{
    assert(self == &root && guid == &gEfiFileSystemInfoGuid);
    if (!label_on_disk)
        return EFI_DEVICE_ERROR; /* A volume whose label cannot be read. */
    EFI_FILE_SYSTEM_INFO *info = buffer;
    for (size_t i = 0; i <= label_length(label_on_disk); ++i)
        info->VolumeLabel[i] = label_on_disk[i];
    *size = SIZE_OF_EFI_FILE_SYSTEM_INFO + (label_length(label_on_disk) + 1) * sizeof(CHAR16);
    return EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self, EFI_FILE_PROTOCOL **out)
{
    assert(self == &fs);
    *out = &root;
    return EFI_SUCCESS;
}

static EFI_STATUS handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out)
{
    for (size_t i = 0; i < sizeof volumes / sizeof volumes[0]; ++i) {
        if (handle != volumes[i])
            continue;
        struct mock_volume *volume = handle;
        if (guid == &gEfiPartitionInfoProtocolGuid) {
            *out = &volume->partition;
        } else {
            assert(guid == &gEfiSimpleFileSystemProtocolGuid);
            files_on_disk = volume->files;
            label_on_disk = volume->label;
            *out = &fs;
        }
        return EFI_SUCCESS;
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS locate_handles(EFI_LOCATE_SEARCH_TYPE search, EFI_GUID *guid, void *key,
                                 UINTN *count, EFI_HANDLE **handles)
{
    assert(search == ByProtocol && guid == &gEfiSimpleFileSystemProtocolGuid && !key);
    if (locate_status != EFI_SUCCESS)
        return locate_status;
    *handles = volumes;
    *count = sizeof volumes / sizeof volumes[0];
    return EFI_SUCCESS;
}

static EFI_STATUS free_pool(void *buffer)
{
    assert(buffer == volumes);
    ++handle_buffer_releases;
    return EFI_SUCCESS;
}

static EFI_FILE_PROTOCOL root = {.Open = open_file, .Close = close_file, .GetInfo = root_info};
static EFI_FILE_PROTOCOL file = {.Close = close_file, .GetInfo = file_info};
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs = {open_volume};

static EFI_STATUS read_key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, EFI_INPUT_KEY *key)
{
    assert(input == gST->ConIn);
    if (input_error)
        return input_error;
    if (key_index == key_count || clock_ns < (uint64_t)keys[key_index].ms * MS)
        return EFI_NOT_READY;

    *key = keys[key_index++].key;
    return EFI_SUCCESS;
}

static EFI_STATUS stall(UINTN us)
{
    assert(us == 10000);
    assert(++stalls < 1500);
    clock_ns += us * 1000 + (uint64_t)stall_delay_ms * MS;
    return stall_error;
}

UINT64 GetPerformanceCounter(void) { return clock_ns; }
UINT64 GetTimeInNanoSecond(UINT64 ticks) { return ticks; }

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL input = {read_key};
static EFI_SYSTEM_TABLE system_table = {&input};
static EFI_BOOT_SERVICES boot_services = {
    .RaiseTPL = mock_raise_tpl,
    .RestoreTPL = mock_restore_tpl,
    .Stall = stall,
    .HandleProtocol = handle_protocol,
    .LocateHandleBuffer = locate_handles,
    .FreePool = free_pool
};
EFI_SYSTEM_TABLE *gST = &system_table;
EFI_BOOT_SERVICES *gBS = &boot_services;

static uint8_t pixels[GUARD + STRIDE * H * 4 + GUARD];
static uint8_t expected[STRIDE * H * 4];
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {W, H, PixelBlueGreenRedReserved8BitPerColor, STRIDE};
static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, 0, sizeof expected};
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {&mode};

static void setup(const struct scheduled_key *sequence, size_t count)
{
    keys = sequence;
    key_count = count;
    key_index = 0;
    clock_ns = 0;
    stalls = 0;
    stall_delay_ms = 0;
    input_error = EFI_SUCCESS;
    stall_error = EFI_SUCCESS;
    mode.FrameBufferBase = (uintptr_t)(pixels + GUARD);
    memset(pixels, 0xa5, sizeof pixels);
    memset(expected, 0xa5, sizeof expected);
}

static void verify_frame(const struct picker_state *state)
{
    struct picker_surface surface = {expected, sizeof expected, STRIDE * 4, W, H};
    assert(picker_render(&surface, state, NULL));
    assert(memcmp(pixels + GUARD, expected, sizeof expected) == 0);
    for (unsigned i = 0; i < GUARD; ++i) {
        assert(pixels[i] == 0xa5);
        assert(pixels[GUARD + sizeof expected + i] == 0xa5);
    }
}

static void countdown_test(void)
{
    static const struct scheduled_key noise[] = {{40, {0, 'x'}}};
    enum picker_action action;
    setup(noise, sizeof noise / sizeof noise[0]);
    stall_delay_ms = 15; /* Simulate a slower host; elapsed time includes more than Stall. */
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && stalls == 4 && key_index == 1);
    struct picker_state state;
    picker_init(&state, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100);
    assert(picker_handle(&state, PICKER_TICK, 50) == PICKER_NO_ACTION);
    verify_frame(&state);

    static const struct scheduled_key at_deadline[] = {{100, {RIGHT, 0}}, {110, {0, '\r'}}};
    setup(at_deadline, sizeof at_deadline / sizeof at_deadline[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && key_index == 2);
}

static void digit_test(void)
{
    enum { WIDTH = 1600, HEIGHT = 1068, BYTES = WIDTH * HEIGHT * 4 };
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION digit_info = {WIDTH, HEIGHT, PixelBlueGreenRedReserved8BitPerColor, WIDTH};
    static const struct scheduled_key confirm[] = {{0, {0, '\r'}}};
    uint8_t *frame = malloc(BYTES);
    assert(frame);
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE digit_mode = {&digit_info, (uintptr_t)frame, BYTES};
    EFI_GRAPHICS_OUTPUT_PROTOCOL digit_gop = {&digit_mode};
    uint32_t signatures[9];
    for (unsigned i = 0; i < 9; ++i) {
        enum picker_action action;
        setup(confirm, 1);
        assert(uefi_picker_run(&digit_gop, PICKER_ANDROID, PICKER_AVAIL_ANDROID, 0,
                               1000 * (i + 1) - 300, &action) == EFI_SUCCESS);
        assert(action == PICKER_BOOT_ANDROID);
        uint32_t signature = 2166136261u;
        unsigned ink = 0;
        for (unsigned y = 694; y < 720; ++y) {
            for (unsigned x = 716; x < 884; ++x) {
                uint8_t shade = frame[(y * WIDTH + x) * 4];
                if (shade) {
                    assert(x >= 795 && x < 805 && y >= 701 && y < 716);
                    ++ink;
                }
                signature = (signature ^ shade) * 16777619u;
            }
        }
        assert(ink > 10);
        for (unsigned prev = 0; prev < i; ++prev)
            assert(signatures[prev] != signature);
        signatures[i] = signature;
    }
    free(frame);
}

static void setup_volume(struct mock_volume *volume, unsigned type, unsigned system,
                         unsigned files, const CHAR16 *label)
{
    memset(volume, 0, sizeof *volume);
    volume->partition.Type = type;
    volume->partition.System = system;
    volume->files = files;
    volume->label = label;
}

static void probe_tests(void)
{
    setup_volume(&config_esp, PARTITION_TYPE_GPT, 1, KERNEL, label_esp);
    assert(!uefi_picker_has_macos(&config_esp, kernel) && closes == 3);
    config_esp.files = ADT;
    assert(!uefi_picker_has_macos(&config_esp, kernel) && closes == 4);
    config_esp.files = KERNEL | ADT;
    assert(uefi_picker_has_macos(&config_esp, kernel) && closes == 8);
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB | DIRECTORY;
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB | EMPTY;
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB;
    assert(uefi_picker_has_file(&config_esp, grub));
    assert(!uefi_picker_has_file(&config_esp, NULL));
    assert(!uefi_picker_has_file(&root, grub));

    setup_volume(&secondary_esp, PARTITION_TYPE_GPT, 1, GRUB | SHIM, label_esp);
    setup_volume(&data_partition, PARTITION_TYPE_GPT, 0, GRUB | SHIM, label_data);
    setup_volume(&mbr_esp, PARTITION_TYPE_MBR, 1, GRUB | SHIM, label_mbr);
    config_esp.files = SHIM;
    EFI_HANDLE volume;
    const CHAR16 *loader = uefi_picker_find_ubuntu(&config_esp, &volume);
    assert(loader && path_equal(loader, shim, sizeof shim) && volume == &config_esp);
    config_esp.files = GRUB | EMPTY;
    loader = uefi_picker_find_ubuntu(&config_esp, &volume);
    assert(loader && path_equal(loader, grub, sizeof grub) && volume == &secondary_esp);
    secondary_esp.files = 0;
    assert(!uefi_picker_find_ubuntu(&config_esp, &volume) && !volume);
    assert(handle_buffer_releases == 3);

    locate_status = EFI_NOT_FOUND;
    assert(!uefi_picker_find_ubuntu(&config_esp, &volume) && !volume);
    assert(handle_buffer_releases == 3);
    locate_status = EFI_SUCCESS;
}

static void windows_probe_tests(void)
{
    EFI_HANDLE volume;
    unsigned releases = handle_buffer_releases;

    /* No bootmgfw.efi anywhere: no tile. */
    config_esp.files = SHIM;
    secondary_esp.files = GRUB | SHIM;
    data_partition.files = GRUB | SHIM;
    mbr_esp.files = GRUB | SHIM;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    assert(++releases == handle_buffer_releases);

    /* One non-ESP FAT volume carries it: found without a partition-type
     * requirement (Windows may own a plain FAT ESP or share ours). */
    data_partition.files |= BOOTMGFW;
    const CHAR16 *loader = uefi_picker_find_windows(&config_esp, &volume);
    assert(loader && path_equal(loader, bootmgfw, sizeof bootmgfw) && volume == &data_partition);
    ++releases;

    /* Two volumes with it: the preferred (config) volume wins. */
    config_esp.files |= BOOTMGFW;
    loader = uefi_picker_find_windows(&config_esp, &volume);
    assert(loader && volume == &config_esp);
    ++releases;
    loader = uefi_picker_find_windows(&data_partition, &volume);
    assert(loader && volume == &data_partition);
    ++releases;

    /* A directory or an empty file in the standard tree is no loader. */
    config_esp.files = BOOTMGFW | DIRECTORY;
    secondary_esp.files = 0;
    data_partition.files = 0;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    ++releases;
    config_esp.files = BOOTMGFW | EMPTY;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    ++releases;

    /* No SimpleFileSystem handles at all: no tile. */
    config_esp.files = BOOTMGFW;
    locate_status = EFI_NOT_FOUND;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    assert(releases == handle_buffer_releases);
    locate_status = EFI_SUCCESS;
}

static void volume_match_tests(void)
{
    /* The partition GUID bytes as they sit in the GPT entry (mixed-endian
     * against the canonical 12345678-9abc-def0-0102-030405060708 text). */
    static const UINT8 config_guid[] = {
        0x78, 0x56, 0x34, 0x12, 0xbc, 0x9a, 0xf0, 0xde, 1, 2, 3, 4, 5, 6, 7, 8
    };
    static const UINT8 data_guid[] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 9, 10, 11, 12, 13, 14, 15, 16
    };
    memcpy(&config_esp.partition.Info.Gpt.UniquePartitionGUID, config_guid, sizeof config_guid);
    memcpy(&data_partition.partition.Info.Gpt.UniquePartitionGUID, data_guid, sizeof data_guid);
    config_esp.partition.Type = PARTITION_TYPE_GPT;
    data_partition.partition.Type = PARTITION_TYPE_GPT;
    config_esp.files = BOOTMGFW;
    data_partition.files = BOOTMGFW;

    assert(uefi_picker_volume_match(&config_esp, config_guid, NULL));
    assert(!uefi_picker_volume_match(&config_esp, data_guid, NULL));
    assert(uefi_picker_volume_match(&config_esp, NULL, label_esp));
    assert(uefi_picker_volume_match(&config_esp, NULL, u"esp"));
    assert(uefi_picker_volume_match(&config_esp, NULL, u"Esp"));
    assert(!uefi_picker_volume_match(&config_esp, NULL, u"DATA"));
    assert(!uefi_picker_volume_match(&config_esp, NULL, u"ESPM"));
    /* Specifiers combine conjunctively. */
    assert(uefi_picker_volume_match(&config_esp, config_guid, label_esp));
    assert(!uefi_picker_volume_match(&config_esp, config_guid, label_data));
    assert(!uefi_picker_volume_match(&config_esp, data_guid, label_esp));
    /* Only GPT partitions carry a unique GUID. */
    assert(!uefi_picker_volume_match(&mbr_esp, data_guid, NULL));
    memcpy(&mbr_esp.partition.Info.Gpt.UniquePartitionGUID, config_guid, sizeof config_guid);
    assert(!uefi_picker_volume_match(&mbr_esp, config_guid, NULL));
    /* Refusals: no volume, no specifiers, unreadable labels. */
    assert(!uefi_picker_volume_match(NULL, config_guid, NULL));
    assert(!uefi_picker_volume_match(&config_esp, NULL, NULL));
    config_esp.label = NULL;
    assert(!uefi_picker_volume_match(&config_esp, NULL, label_esp));
    config_esp.label = label_esp;
}

static void subset_tests(void)
{
    static const unsigned centers[][5] = {
        {160}, {128, 192}, {96, 160, 224}, {64, 128, 192, 256}, {32, 96, 160, 224, 288}
    };
    static const struct scheduled_key nav[] = {
        {0, {RIGHT, 0}}, {10, {RIGHT, 0}}, {20, {RIGHT, 0}}, {30, {0, '\r'}}
    };
    static const struct scheduled_key only_options[] = {
        {0, {0, '\r'}}, {10, {ESC, 0}}, {20, {ESC, 0}}
    };
    enum picker_action action;
    for (unsigned mask = 0; mask <= PICKER_AVAIL_ALL; ++mask) {
        enum picker_item last = PICKER_OPTIONS;
        unsigned count = 0;
        for (enum picker_item item = PICKER_MACOS; item < PICKER_OPTIONS; ++item) {
            if (mask & (1u << item)) {
                assert(picker_default_item(item, mask) == item);
                last = item;
                ++count;
            } else {
                assert(picker_default_item(item, mask) == picker_default_item(PICKER_OPTIONS, mask));
            }
        }
        if (count) {
            setup(nav + 4 - count, count);
            assert(uefi_picker_run(&gop, PICKER_OPTIONS, mask, 0, 0, &action) == EFI_SUCCESS);
            assert(action == (enum picker_action)(PICKER_BOOT_MACOS + last));
        } else {
            setup(only_options, sizeof only_options / sizeof only_options[0]);
            assert(uefi_picker_run(&gop, PICKER_MACOS, 0, 0, 9000, &action) == EFI_ABORTED);
            assert(action == PICKER_NO_ACTION && key_index == 3);
        }
        unsigned painted = 0;
        for (unsigned x = 0; x < W; ++x) {
            unsigned card = 0;
            while (card <= count && abs((int)x - (int)centers[count][card]) > 22)
                ++card;
            for (unsigned y = 90; y < 124; ++y) {
                const uint8_t *pixel = pixels + GUARD + (y * STRIDE + x) * 4;
                if (pixel[0] || pixel[1] || pixel[2]) {
                    assert(card <= count);
                    painted |= 1u << card;
                }
            }
        }
        assert(painted == (1u << (count + 1)) - 1);
    }
}

static void boot_tests(void)
{
    static const struct scheduled_key keyboard[] = {{0, {DOWN, 0}}, {10, {VOLUME_DOWN, 0}}, {20, {0, ' '}}};
    enum picker_action action;
    setup(keyboard, sizeof keyboard / sizeof keyboard[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU);
    struct picker_state state;
    picker_init(&state, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    verify_frame(&state);

    static const struct scheduled_key keypad[] = {{0, {LEFT, 0}}, {10, {RIGHT, 0}}, {20, {0, '\r'}}};
    unsigned options_mask = 1u << PICKER_TOOLS;
    setup(keypad, sizeof keypad / sizeof keypad[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_MACOS, options_mask, 500, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_MACOS, options_mask, 0);
    verify_frame(&state);
}

static void windows_tests(void)
{
    static const struct scheduled_key keyboard[] = {
        {0, {DOWN, 0}}, {10, {DOWN, 0}}, {20, {DOWN, 0}}, {30, {0, '\r'}}
    };
    enum picker_action action;
    /* The Windows tile sits between Ubuntu and Options and launches like the
     * other OS tiles, from keys or the volume keys. */
    setup(keyboard, sizeof keyboard / sizeof keyboard[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_WINDOWS);
    struct picker_state state;
    picker_init(&state, PICKER_WINDOWS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    verify_frame(&state);

    static const struct scheduled_key volume[] = {
        {0, {VOLUME_DOWN, 0}}, {10, {VOLUME_DOWN, 0}}, {20, {VOLUME_DOWN, 0}}, {30, {0, '\r'}}
    };
    setup(volume, sizeof volume / sizeof volume[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_WINDOWS);

    /* Without detection there is no tile: the same two DOWNs land on Ubuntu
     * and the countdown, layout and launch behavior are exactly today's. */
    static const struct scheduled_key four_tile[] = {{0, {DOWN, 0}}, {10, {DOWN, 0}}, {20, {0, '\r'}}};
    setup(four_tile, sizeof four_tile / sizeof four_tile[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL & ~PICKER_AVAIL_WINDOWS,
                           PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU && key_index == 3);
}

static void options_tests(void)
{
    static const struct scheduled_key options[] = {
        {0, {UP, 0}}, {10, {0, '\r'}}, {20, {0, '\r'}},
        {510, {0, '\r'}}, {530, {0, '\r'}}, {1150, {0, '\r'}}
    };
    enum picker_action action;
    setup(options, sizeof options / sizeof options[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_FASTBOOT && key_index == 6);

    struct picker_state state;
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    picker_handle(&state, PICKER_PREVIOUS, 0);
    picker_handle(&state, PICKER_CONFIRM, 0);
    verify_frame(&state);

    for (unsigned steps = 1; steps <= 3; ++steps) {
        struct scheduled_key nav[] = {
            {0, {VOLUME_UP, 0}}, {10, {0, '\r'}}, {20, {RIGHT, 0}},
            {30, {RIGHT, 0}}, {40, {RIGHT, 0}}, {50, {0, '\r'}}
        };
        nav[steps + 2] = nav[5];
        setup(nav, steps + 3);
        assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
        assert(action == (enum picker_action)(PICKER_FASTBOOT + steps));
    }

    static const struct scheduled_key back[] = {
        {0, {LEFT, 0}}, {10, {0, '\r'}}, {20, {ESC, 0}}, {30, {ESC, 0}}
    };
    setup(back, sizeof back / sizeof back[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 3000, &action) == EFI_ABORTED);
    assert(action == PICKER_NO_ACTION && key_index == 4);
}

static void error_tests(void)
{
    enum picker_action action;
    setup(NULL, 0);
    assert(uefi_picker_run(NULL, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelFormat = PixelBltOnly;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    mode.FrameBufferSize = sizeof expected - (STRIDE - W) * 4 - 1;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    mode.FrameBufferSize = sizeof expected;
    info.PixelsPerScanLine = W - 1;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelsPerScanLine = STRIDE;
    gST->ConIn = NULL;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    gST->ConIn = &input;
    for (size_t i = 0; i < sizeof pixels; ++i)
        assert(pixels[i] == 0xa5);
    input_error = EFI_DEVICE_ERROR;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_DEVICE_ERROR);
    input_error = EFI_SUCCESS;
    stall_error = EFI_DEVICE_ERROR;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_DEVICE_ERROR);
    assert(action == PICKER_NO_ACTION);
}

struct scheduled_report {
    unsigned ms;
    uint8_t usages[6];
};

struct cover {
    struct pogo_uefi_kb kb;
    const struct scheduled_report *reports;
    unsigned count, next, stop_steps;
    bool attached, fail_release;
};

static bool cover_ready(const struct cover *cover)
{
    return cover->next < cover->count && clock_ns >= (uint64_t)cover->reports[cover->next].ms * MS;
}

static bool cover_sample(void *context, bool *status_high, bool *frame_ready)
{
    struct cover *cover = context;
    assert(!cover->stop_steps);
    *status_high = cover->attached;
    *frame_ready = cover_ready(cover);
    return true;
}

static int cover_transfer(void *context, uint8_t address, const uint8_t *tx, size_t tx_bytes,
                          uint8_t *rx, size_t rx_bytes, unsigned timeout)
{
    struct cover *cover = context;
    assert(address == 0x4c && tx[0] == 0x4c && timeout == POGO_UEFI_I2C_TIMEOUT_US);
    if (!rx) {
        assert(tx_bytes == 67 && cover->stop_steps == (tx[9] ? 0u : 1u));
        return 0;
    }
    assert(!cover->stop_steps && tx_bytes == 1 && rx_bytes == POGO_UEFI_FRAME_BYTES);
    memset(rx, 0, rx_bytes);
    rx[0] = 0x57;
    if (!cover->attached) {
        rx[2] = 0x39;
        rx[3] = 0x23;
        rx[5] = 0x38;
        rx[6] = 0x80;
        rx[7] = 0xa2;
        rx[12] = 1;
        cover->attached = true;
    } else if (cover_ready(cover)) {
        rx[2] = 0x39;
        rx[3] = 5;
        memcpy(rx + 6, cover->reports[cover->next++].usages, 6);
    }
    for (unsigned i = 2; i < 67; ++i)
        rx[67] = (uint8_t)(rx[67] + rx[i]);
    return POGO_UEFI_FRAME_BYTES;
}

static bool cover_mask(void *context)
{
    struct cover *cover = context;
    assert(++cover->stop_steps == 1);
    return true;
}

static bool cover_sleep_reset(void *context, unsigned settle_us)
{
    struct cover *cover = context;
    assert(settle_us == 10000);
    assert(++cover->stop_steps == 2);
    return true;
}

static bool cover_release(void *context)
{
    struct cover *cover = context;
    assert(++cover->stop_steps == 3);
    return !cover->fail_release;
}

static void start_cover(struct cover *cover, const struct scheduled_report *reports, unsigned count)
{
    static const struct pogo_uefi_io io = {
        cover_sample, cover_transfer, cover_mask, cover_sleep_reset, cover_release
    };
    memset(cover, 0, sizeof *cover);
    cover->reports = reports;
    cover->count = count;
    assert(pogo_uefi_kb_start(&cover->kb, &io, cover));
}

static void combined_input_tests(void)
{
    struct cover cover;
    enum picker_action action;
    static const struct scheduled_key usb_and_keypad[] = {{0, {RIGHT, 0}}, {0, {LEFT, 0}}};
    static const struct scheduled_report right_enter[] = {{0, {0x4f, 0x28}}};
    static const struct scheduled_report left_enter[] = {{0, {0x50, 0x28}}};
    config_esp.files = KERNEL | ADT;
    secondary_esp.files = GRUB;
    unsigned available = 0;
    EFI_HANDLE volume;
    if (uefi_picker_has_macos(&config_esp, kernel))
        available |= PICKER_AVAIL_MACOS;
    if (uefi_picker_find_ubuntu(&config_esp, &volume))
        available |= PICKER_AVAIL_UBUNTU;
    assert(available == (PICKER_AVAIL_MACOS | PICKER_AVAIL_UBUNTU));

    setup(usb_and_keypad, 2);
    start_cover(&cover, right_enter, 1);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_ANDROID, available, PICKER_ALL_OPTIONS,
                                    500, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU && key_index == 2 && cover.next == 1);
    assert(cover.stop_steps == 3 && pogo_uefi_kb_exit_boot_services(&cover.kb));

    setup(NULL, 0);
    start_cover(&cover, NULL, 0);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_ANDROID, available, PICKER_ALL_OPTIONS,
                                    100, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS && stalls == 10 && cover.stop_steps == 3);

    static const struct scheduled_key to_options[] = {{0, {UP, 0}}};
    static const struct scheduled_report confirm[] = {
        {10, {0x2c}}, {20, {0x2c}}, {30, {0}}, {40, {0x2c}}
    };
    setup(to_options, 1);
    start_cover(&cover, confirm, 4);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 500, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_FASTBOOT && stalls == 4 && cover.stop_steps == 3);

    setup(NULL, 0);
    start_cover(&cover, left_enter, 1);
    gST->ConIn = NULL;
    assert(uefi_picker_run_with_pogo(&gop, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                    0, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && cover.stop_steps == 3);
    gST->ConIn = &input;

    setup(NULL, 0);
    start_cover(&cover, left_enter, 1);
    cover.fail_release = true;
    assert(uefi_picker_run_with_pogo(&gop, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                    0, &action, &cover.kb) == EFI_DEVICE_ERROR);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);

    static const struct scheduled_report escape[] = {{0, {0x29}}};
    setup(NULL, 0);
    start_cover(&cover, escape, 1);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action, &cover.kb) == EFI_ABORTED);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);

    setup(NULL, 0);
    start_cover(&cover, NULL, 0);
    assert(uefi_picker_run_with_pogo(NULL, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action, &cover.kb) == EFI_UNSUPPORTED);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);
}

static void store64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* A selector record: magic written last, version, flag_ok|flag, the decision, keys, wrote|flag-now. */
static void fill_record(uint8_t *rec, uint64_t magic, uint64_t version, uint64_t target, uint64_t flag_now)
{
    store64(rec + 8 * UEFI_REC_MAGIC, magic);
    store64(rec + 8 * UEFI_REC_VERSION, version);
    store64(rec + 8 * UEFI_REC_FLAG_READ, 1u << 8 | 0x00);
    store64(rec + 8 * UEFI_REC_TARGET, target);
    store64(rec + 8 * UEFI_REC_KEYS, 0);
    store64(rec + 8 * UEFI_REC_FLAG_NOW, flag_now);
}

static void record_tests(void)
{
    static const uint64_t other_targets[] = {0, 1, 3, 5, 1000}; /* piano_target STOCK/ANDROID/FASTBOOT plus unknowns */
    uint8_t rec[UEFI_PICKER_RECORD_BYTES], window[UEFI_PICKER_RECORD_BYTES + 1];

    /* Fresh records win over the config default in both directions. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_MACOS, 0x00);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0x00, 1, PICKER_UBUNTU) == PICKER_MACOS);

    /* The wrote bit in r[5]'s high half does not affect freshness; consumed one-shots compare clean. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU,
                (uint64_t)1 << 32 | 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);

    /* Stale (the FD was fastboot-booted without the selector) falls back to the config default. */
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xA1, 1, PICKER_ANDROID) == PICKER_ANDROID);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0x00);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Unreadable flag or record, or a null record, is stale by definition. */
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 0, PICKER_UBUNTU) == PICKER_UBUNTU);
    assert(uefi_picker_preferred_from_record(NULL, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Truncated input: len must cover all six fields. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    for (size_t len = 0; len < UEFI_PICKER_RECORD_BYTES; ++len)
        assert(uefi_picker_preferred_from_record(rec, len, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Bad magic or version. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC ^ 1, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION + 1, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, 0, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Only the macOS and Ubuntu decisions are preferences; STOCK, ANDROID, FASTBOOT and unknowns fall back. */
    for (size_t i = 0; i < sizeof other_targets / sizeof other_targets[0]; ++i) {
        fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, other_targets[i], 0xE8);
        assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
        assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_ANDROID) == PICKER_ANDROID);
    }

    /* Byte-wise reads make even an unaligned but complete window readable. */
    fill_record(window + 1, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(window + 1, UEFI_PICKER_RECORD_BYTES, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);
}

int main(void)
{
    countdown_test();
    digit_test();
    probe_tests();
    windows_probe_tests();
    volume_match_tests();
    subset_tests();
    boot_tests();
    windows_tests();
    options_tests();
    error_tests();
    combined_input_tests();
    record_tests();
    puts("PASS: mock ESP files, Windows scan and volume specifiers, OS subsets, GOP guards, ConIn and Pogo, numeric countdown, eight actions, teardown and selector decision records");
    return 0;
}
