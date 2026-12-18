// SPDX-License-Identifier: AGPL-3.0-or-later
#include <board_ops.h>

#include "fogorow-boot-menu.h"
#include "fogorow-dsu.h"

// Tinno LK for fogorow, UTA34.82-97.
#define LK_VIDEO_CLEAR            0x4C43C0DC
#define LK_VIDEO_SURFACE          0x4C532DC0
#define LK_VIDEO_SET_CURSOR       0x4C43BF88
#define LK_DELAY_MS               0x4C45CE20
#define LK_WATCHDOG_KICK          0x4C45D2B8
#define LK_MD_UDC_OFFSET          0x04608000u
#define LK_MD_UDC_SIZE            0x0169A000u

#define VOLUME_UP 0
#define VOLUME_DOWN 17
#define POLL_MS 40
#define MENU_TIMEOUT_MS 8000
#define SLOT_MAX_LEN 24
#define SLOT_COUNT 2
#define MENU_ENV "kaeru.fogorow_slots"

static bool menu_available;
static char rom_slots[SLOT_COUNT][SLOT_MAX_LEN + 1];

static bool valid_slot(const char* name, size_t len) {
    if (!len || len > SLOT_MAX_LEN)
        return false;

    if ((len == 5 && memcmp(name, "stock", 5) == 0) ||
        (len == 3 && memcmp(name, "off", 3) == 0))
        return false;

    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static unsigned parse_slots(const char* config, char slots[SLOT_COUNT][SLOT_MAX_LEN + 1]) {
    if (!config)
        return 0;

    const char* sep = strchr(config, ',');
    size_t first = sep ? (size_t)(sep - config) : strlen(config);
    if (!valid_slot(config, first))
        return 0;

    if (sep) {
        const char* second = sep + 1;
        size_t len = strlen(second);
        if (!valid_slot(second, len) || (len == first && memcmp(config, second, len) == 0))
            return 0;

        memcpy(slots[1], second, len);
        slots[1][len] = '\0';
    }

    memcpy(slots[0], config, first);
    slots[0][first] = '\0';
    return sep ? 2 : 1;
}

void fogorow_boot_menu_init(void) {
    menu_available = READ16(LK_VIDEO_CLEAR) == 0x4b0a &&
                     READ16(LK_VIDEO_SET_CURSOR) == 0x2800 &&
                     READ16(LK_DELAY_MS) == 0xf7ff && READ16(LK_WATCHDOG_KICK) == 0xf247;
    if (!menu_available)
        printf("fogorow boot menu: unsupported LK layout\n");
}

static bool metadata_read(void* context, void* dst, uint64_t offset, size_t size) {
    return storage_part_read(context, dst, offset, size) == (ssize_t)size;
}

static bool metadata_write(void* context, void* data, uint64_t offset, size_t size) {
    return size == BLOCK_SIZE && offset % BLOCK_SIZE == 0 &&
           storage_part_write(context, data, offset, size) == (ssize_t)size;
}

static void draw_menu(unsigned count, unsigned selected) {
    ((void (*)(void))(LK_VIDEO_CLEAR | 1))();
    ((void (*)(int, int))(LK_VIDEO_SET_CURSOR | 1))(3, 0);

    video_printf("  FOGOROW BOOT MANAGER\n\n");
    video_printf("  %c Android original\n", selected == 0 ? '>' : ' ');
    for (unsigned i = 0; i < count; i++)
        video_printf("  %c %s\n", selected == i + 1 ? '>' : ' ', rom_slots[i]);
    video_printf("\n  Vol+ cambiar / Vol- confirmar\n  8 s: Android original\n");
}

void fogorow_boot_menu_show(void) {
    if (!menu_available || get_bootmode() != BOOTMODE_NORMAL)
        return;

    unsigned count = parse_slots(get_env(MENU_ENV), rom_slots);
    if (!count)
        return;

    const struct part_info* partition = storage_part_find("md_udc");
    if (!partition || partition->start_block != LK_MD_UDC_OFFSET / BLOCK_SIZE ||
        partition->size_blocks != LK_MD_UDC_SIZE / BLOCK_SIZE) {
        printf("fogorow boot menu: unexpected metadata partition layout\n");
        return;
    }

    const struct fogorow_dsu_io io = {
        .context = (void*)partition,
        .size = (uint64_t)partition->size_blocks * BLOCK_SIZE,
        .read = metadata_read,
        .write = metadata_write,
    };
    unsigned available = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (fogorow_dsu_available(&io, rom_slots[i])) {
            if (available != i)
                memcpy(rom_slots[available], rom_slots[i], sizeof(rom_slots[i]));
            ++available;
        }
    }
    if (!available) {
        printf("fogorow boot menu: no compatible one-shot DSU installations\n");
        return;
    }
    count = available;

    const uintptr_t surface = READ32(LK_VIDEO_SURFACE);
    if (!surface || !READ32(surface + 0xc) || !READ32(surface + 0x18)) {
        printf("fogorow boot menu: LK console is not initialized\n");
        return;
    }

    unsigned selected = 0;
    draw_menu(count, selected);
    bool up_held = true;
    bool down_held = true;
    for (unsigned elapsed = 0; elapsed < MENU_TIMEOUT_MS; elapsed += POLL_MS) {
        ((void (*)(void))(LK_WATCHDOG_KICK | 1))();
        ((void (*)(unsigned))(LK_DELAY_MS | 1))(POLL_MS);
        bool up = mtk_detect_key(VOLUME_UP);
        bool down = mtk_detect_key(VOLUME_DOWN);
        if (up && !up_held && !down) {
            selected = (selected + 1) % (count + 1);
            draw_menu(count, selected);
        } else if (down && !down_held && !up) {
            if (selected && !fogorow_dsu_select(&io, rom_slots[selected - 1])) {
                video_printf("\n  No se pudo seleccionar DSU.\n");
                printf("fogorow boot menu: DSU selection failed\n");
                ((void (*)(unsigned))(LK_DELAY_MS | 1))(1000);
            }
            break;
        }
        up_held = up;
        down_held = down;
    }
}

static void cmd_boot_menu(const char* arg, void* data, unsigned sz) {
    (void)data;
    (void)sz;

    if (!menu_available) {
        fastboot_fail("Boot menu unavailable on this LK");
        return;
    }
    arg = arg ? skip_spaces(arg) : "";
    if (!*arg) {
        const char* config = get_env(MENU_ENV);
        fastboot_info("Usage: fastboot oem boot-menu <name[,name]|off>");
        fastboot_info(config ? config : "off");
        fastboot_okay("");
        return;
    }

    char slots[SLOT_COUNT][SLOT_MAX_LEN + 1];
    if (strcmp(arg, "off") != 0 && !parse_slots(arg, slots)) {
        fastboot_fail("Use up to two different names: letters/numbers/_/-");
        return;
    }
    if (set_env(MENU_ENV, (char*)arg) != 0) {
        fastboot_fail("Could not save boot menu configuration");
        return;
    }
    fastboot_okay("");
}

FASTBOOT_CMD(fogorow_boot_menu, "oem boot-menu", cmd_boot_menu, 1);
