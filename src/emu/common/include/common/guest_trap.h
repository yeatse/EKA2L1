/*
 * Copyright (c) 2026 EKA2L1 Team.
 *
 * This file is part of EKA2L1 project.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <string>

// Diagnostic trap for code relocated from a foreign image: accesses into the image's
// original address range are logged as missed relocations. Off unless OOT3D_TRAP_ENABLE=1.
namespace eka2l1::common::guest_trap {
    enum access_kind : int {
        access_read = 0,
        access_write = 1,
        access_exec = 2
    };

    enum access_action {
        action_normal,
        action_skip_tlb,
        action_fault
    };

    constexpr std::uint32_t ORIGINAL_IMAGE_BASE = 0x00100000;

    // Zero while disarmed, so the range test fails on its first compare.
    extern std::uint32_t armed_image_end;

    inline bool in_range(const std::uint32_t addr) {
        return (addr < armed_image_end) && (addr >= ORIGINAL_IMAGE_BASE);
    }

    bool enabled();

    extern std::atomic<bool> trace_edges;
    void record_edge(std::uint32_t pc, std::uint32_t target);

    // Parses an "OOT3D_TRAP ..." debug print. Returns true if the trap window changed.
    bool handle_marker(const std::string &line);

    access_action check_access(const std::uint32_t addr, const std::uint32_t pc, const std::uint32_t lr,
        const access_kind kind, const bool mapped);

    void check_tls_read(const std::uint32_t pc, const std::uint32_t lr);

    // True once after a hit that should stop in the debugger.
    bool take_pending_break();
}
