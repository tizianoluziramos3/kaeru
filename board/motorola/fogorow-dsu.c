// SPDX-License-Identifier: AGPL-3.0-or-later
#include "fogorow-dsu.h"

#include <lib/string.h>

#define SECTOR 512u
#define BLOCK 4096u
#define EXT4_EXTENTS 0x00080000u
#define EXT4_INDEX 0x00001000u
#define REGULAR 0x8000u
#define DIRECTORY 0x4000u
#define SLOT_MAX 24

static const char disabled[] = "disabled";
static const char one_shot_attempt[] = "00000000";

struct filesystem {
    const struct fogorow_dsu_io* io;
    uint32_t blocks, inodes, inodes_per_group, inode_size, descriptor_size, checksum_seed;
};

struct inode {
    uint32_t number;
    uint32_t checksum_seed;
    uint32_t size;
    uint16_t mode;
    uint16_t links;
    uint8_t extent_root[60];
};

struct dsu_installation {
    struct filesystem fs;
    uint64_t status_offset, active_offset;
    char active[SLOT_MAX + 1];
};

static uint8_t buffer[BLOCK] __attribute__((aligned(64)));
static uint8_t expected_sector[SECTOR] __attribute__((aligned(64)));

static uint16_t le16(const uint8_t* b) {
    return (uint16_t)b[0] | (uint16_t)b[1] << 8;
}

static uint32_t le32(const uint8_t* b) {
    return (uint32_t)le16(b) | (uint32_t)le16(b + 2) << 16;
}

static uint32_t crc32c(uint32_t crc, const uint8_t* b, size_t length) {
    while (length--) {
        crc ^= *b++;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78u : 0);
    }
    return crc;
}

static uint32_t crc_number(uint32_t crc, uint32_t value) {
    uint8_t bytes[] = {value, value >> 8, value >> 16, value >> 24};
    return crc32c(crc, bytes, sizeof(bytes));
}

static bool read_block(const struct filesystem* fs, uint32_t number) {
    return number && number < fs->blocks &&
           fs->io->read(fs->io->context, buffer, (uint64_t)number * BLOCK, BLOCK);
}

static bool open_fs(struct filesystem* fs, const struct fogorow_dsu_io* io) {
    if (!io || !io->read || !io->write || io->size < 2 * BLOCK || !io->read(io->context, buffer, 1024, 1024))
        return false;

    const uint32_t incompat = le32(buffer + 96);
    const uint32_t ro_compat = le32(buffer + 100);
    const uint32_t allowed_incompat = 0x122c2; // filetype, extents, 64bit, flex_bg, csum_seed, encrypt
    const uint32_t allowed_ro_compat = 0xa57b;
    if (le16(buffer + 56) != 0xef53 || le16(buffer + 58) != 1 ||
        le32(buffer + 24) != 2 || le32(buffer + 20) != 0 ||
        (incompat & ~allowed_incompat) || !(incompat & 0x40) ||
        !(ro_compat & 0x400) || (ro_compat & ~allowed_ro_compat) ||
        buffer[373] != 1 || crc32c(~0u, buffer, 1020) != le32(buffer + 1020))
        return false;

    fs->io = io;
    fs->blocks = le32(buffer + 4);
    fs->inodes = le32(buffer);
    fs->inodes_per_group = le32(buffer + 40);
    fs->inode_size = le16(buffer + 88);
    fs->descriptor_size = (incompat & 0x80) ? le16(buffer + 254) : 32;
    fs->checksum_seed = (incompat & 0x2000) ? le32(buffer + 624) :
                        crc32c(~0u, buffer + 104, 16);
    return fs->blocks >= 2 && (uint64_t)fs->blocks * BLOCK <= io->size &&
           (!(incompat & 0x80) || le32(buffer + 336) == 0) &&
           fs->inodes >= 2 && fs->inodes_per_group &&
           (fs->inode_size == 128 || fs->inode_size == 256 || fs->inode_size == 512) &&
           (fs->descriptor_size == 32 || fs->descriptor_size == 64);
}

static bool read_inode(const struct filesystem* fs, uint32_t number, struct inode* out) {
    if (!number || number > fs->inodes)
        return false;

    uint32_t group = (number - 1) / fs->inodes_per_group;
    uint32_t desc_per_block = BLOCK / fs->descriptor_size;
    if (!read_block(fs, 1 + group / desc_per_block))
        return false;

    uint8_t* desc = buffer + group % desc_per_block * fs->descriptor_size;
    uint16_t desc_checksum = le16(desc + 30);
    desc[30] = desc[31] = 0;
    if ((uint16_t)crc32c(crc_number(fs->checksum_seed, group), desc, fs->descriptor_size) !=
        desc_checksum || (fs->descriptor_size == 64 && le32(desc + 40)))
        return false;

    uint32_t table = le32(desc + 8);
    uint64_t offset = (uint64_t)table * BLOCK +
                      (uint64_t)((number - 1) % fs->inodes_per_group) * fs->inode_size;
    if (!table || offset / BLOCK >= fs->blocks)
        return false;

    if (!read_block(fs, (uint32_t)(offset / BLOCK)))
        return false;

    uint8_t* raw = buffer + offset % BLOCK;
    uint32_t seed = crc_number(crc_number(fs->checksum_seed, number), le32(raw + 100));
    uint32_t checksum = le16(raw + 124);
    raw[124] = raw[125] = 0;
    const bool high_checksum = fs->inode_size > 128 && le16(raw + 128) >= 4;
    if (high_checksum) {
        checksum |= (uint32_t)le16(raw + 130) << 16;
        raw[130] = raw[131] = 0;
    }
    const uint32_t calculated = crc32c(seed, raw, fs->inode_size);
    if ((high_checksum ? calculated : (uint16_t)calculated) != checksum)
        return false;

    uint32_t flags = le32(raw + 32);
    if (!(flags & EXT4_EXTENTS) ||
        (flags & (EXT4_INDEX | 0x10000000u | 0x800u | 0x4u | 0x4000u | 0x100000u | 0x200000u | 0x40000000u)) ||
        le32(raw + 20) || le32(raw + 108))
        return false;

    out->number = number;
    out->checksum_seed = seed;
    out->size = le32(raw + 4);
    out->mode = le16(raw) & 0xf000;
    out->links = le16(raw + 26);
    memcpy(out->extent_root, raw + 40, sizeof(out->extent_root));
    return out->links != 0;
}

static uint32_t extent_block(const struct filesystem* fs, const struct inode* inode,
                             uint32_t logical) {
    const uint8_t* root = inode->extent_root;
    uint16_t entries = le16(root + 2);
    if (le16(root) != 0xf30a || entries > 4 || entries > le16(root + 4) ||
        le16(root + 6) != 0)
        return 0;

    for (uint16_t i = 0; i < entries; ++i) {
        const uint8_t* extent = root + 12 + i * 12;
        uint32_t first = le32(extent);
        uint16_t length = le16(extent + 4);
        if (logical >= first && logical - first < length) {
            uint32_t base = le32(extent + 8);
            if (length > 32768 || le16(extent + 6) || !base || base >= fs->blocks ||
                length > fs->blocks - base)
                return 0;
            return base + logical - first;
        }
    }
    return 0;
}

// -1 means an invalid or unreadable directory, 0 means the name is absent.
static int32_t find_entry(const struct filesystem* fs, const struct inode* dir,
                          const char* name) {
    if (dir->mode != DIRECTORY || !dir->size || dir->size % BLOCK || dir->size > BLOCK * 64)
        return -1;

    const size_t name_length = strlen(name);
    const unsigned dir_tail = BLOCK - 12;
    for (uint32_t logical = 0; logical < dir->size / BLOCK; ++logical) {
        if (!read_block(fs, extent_block(fs, dir, logical)) ||
            le32(buffer + dir_tail) || le16(buffer + dir_tail + 4) != 12 ||
            buffer[dir_tail + 6] || buffer[dir_tail + 7] != 0xde ||
            crc32c(dir->checksum_seed, buffer, dir_tail) != le32(buffer + BLOCK - 4))
            return -1;

        for (unsigned offset = 0; offset < dir_tail;) {
            const uint8_t* entry = buffer + offset;
            uint16_t record = le16(entry + 4);
            if (record < 8 || record % 4 || record > dir_tail - offset ||
                entry[6] > record - 8)
                return -1;

            uint32_t inode = le32(entry);
            if (inode && entry[6] == name_length && !memcmp(entry + 8, name, name_length))
                return inode <= fs->inodes ? (int32_t)inode : -1;
            offset += record;
        }
    }
    return 0;
}

static bool child(const struct filesystem* fs, const struct inode* dir,
                  const char* name, struct inode* out) {
    int32_t found = find_entry(fs, dir, name);
    return found > 0 && read_inode(fs, (uint32_t)found, out);
}

static bool small_file(const struct filesystem* fs, const struct inode* file,
                       void* value, size_t length, uint64_t* position) {
    if (file->mode != REGULAR || file->links != 1 || file->size != length ||
        !length || length > SECTOR)
        return false;

    uint32_t block = extent_block(fs, file, 0);
    if (!read_block(fs, block))
        return false;

    memcpy(value, buffer, length);
    if (position)
        *position = (uint64_t)block * BLOCK;
    return true;
}

static bool update_idle(const struct filesystem* fs, const struct inode* root) {
    int32_t ota = find_entry(fs, root, "ota");
    if (ota <= 0)
        return ota == 0;

    struct inode directory, state;
    if (!read_inode(fs, ota, &directory))
        return false;

    int32_t entry = find_entry(fs, &directory, "state");
    if (entry <= 0)
        return entry == 0;

    // SnapshotUpdateStatus { state: None }. Android 14 can serialize the
    // default as an empty message, or as the explicit zero enum.
    if (!read_inode(fs, entry, &state) || state.mode != REGULAR)
        return false;
    if (state.size == 0)
        return true;
    uint8_t value[2];
    return small_file(fs, &state, value, sizeof(value), 0) && value[0] == 8 && value[1] == 0;
}

static size_t safe_length(const char* slot) {
    if (!slot)
        return 0;
    size_t length = 0;
    for (; length <= SLOT_MAX && slot[length]; ++length) {
        char c = slot[length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return length <= SLOT_MAX ? length : 0;
}

static bool read_installation(struct dsu_installation* installed,
                              const struct fogorow_dsu_io* io, const char* slot) {
    const size_t len = safe_length(slot);
    struct inode root, gsi, dsu, file, target;
    char status[sizeof(disabled) - 1];
    char one_shot, complete[2];
    struct filesystem* fs = &installed->fs;
    if (!len || !open_fs(fs, io) || !read_inode(fs, 2, &root) || !update_idle(fs, &root) ||
        !child(fs, &root, "gsi", &gsi) || !child(fs, &gsi, "dsu", &dsu) ||
        !child(fs, &dsu, "install_status", &file) ||
        !small_file(fs, &file, status, sizeof(status), &installed->status_offset) ||
        memcmp(status, disabled, sizeof(status)) ||
        !child(fs, &dsu, "one_shot_boot", &file) || !small_file(fs, &file, &one_shot, 1, 0) ||
        one_shot != '1' || !child(fs, &dsu, "active", &file) ||
        !small_file(fs, &file, installed->active, len, &installed->active_offset))
        return false;

    installed->active[len] = '\0';
    return installed->active_offset != installed->status_offset &&
           safe_length(installed->active) == len &&
           child(fs, &dsu, slot, &target) && child(fs, &target, "complete", &file) &&
           small_file(fs, &file, complete, sizeof(complete), 0) && !memcmp(complete, "OK", 2) &&
           child(fs, &target, "install_dir", &file) && file.mode == REGULAR && file.size != 0 &&
           child(fs, &target, "lp_metadata", &file) && file.mode == REGULAR && file.size != 0;
}

static bool replace_prefix(const struct fogorow_dsu_io* io, uint64_t offset,
                           const char* old, const char* replacement, size_t length) {
    if (length > sizeof(expected_sector) ||
        !io->read(io->context, expected_sector, offset, SECTOR) ||
        memcmp(expected_sector, old, length))
        return false;

    memcpy(expected_sector, replacement, length);
    return io->write(io->context, expected_sector, offset, SECTOR) &&
           io->read(io->context, buffer, offset, SECTOR) &&
           memcmp(buffer, expected_sector, SECTOR) == 0;
}

bool fogorow_dsu_available(const struct fogorow_dsu_io* io, const char* slot) {
    struct dsu_installation installed;
    return read_installation(&installed, io, slot);
}

bool fogorow_dsu_select(const struct fogorow_dsu_io* io, const char* slot) {
    struct dsu_installation installed;
    if (!read_installation(&installed, io, slot))
        return false;

    // First choose the name while Android still sees DSU as disabled.
    if (strcmp(installed.active, slot) &&
        !replace_prefix(io, installed.active_offset, installed.active, slot, strlen(slot)))
        return false;

    // Enable only after the name was written and read back. Android's existing
    // one-shot handling rewrites the fixed-length value to "disabled".
    return replace_prefix(io, installed.status_offset, disabled, one_shot_attempt,
                          sizeof(disabled) - 1);
}
