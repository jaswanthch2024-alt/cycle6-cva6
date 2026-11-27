// SPDX-License-Identifier: GPL-3.0-or-later
// Default memory size, used for the start value of sp. The VP's memory model
// (Memory.h) has the same size.
#pragma once

namespace riscv_tlm {
constexpr int DEFAULT_MEMORY_SIZE = 0x20000000; // 512 MB
}
