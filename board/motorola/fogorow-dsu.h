// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct fogorow_dsu_io {
    void* context;
    uint64_t size;
    bool (*read)(void* context, void* buffer, uint64_t offset, size_t size);
    bool (*write)(void* context, void* buffer, uint64_t offset, size_t size);
};

bool fogorow_dsu_available(const struct fogorow_dsu_io* io, const char* slot);
bool fogorow_dsu_select(const struct fogorow_dsu_io* io, const char* slot);
