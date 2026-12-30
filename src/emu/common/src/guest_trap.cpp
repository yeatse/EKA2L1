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

#include <common/guest_trap.h>
#include <common/log.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace eka2l1::common::guest_trap {
    std::uint32_t armed_image_end = 0;
    std::atomic<bool> trace_edges{ false };

    namespace {
        constexpr std::size_t MAX_UNIQUE_REPORTS = 4096;
        constexpr const char *MARKER = "OOT3D_TRAP";

        struct trap_state {
            std::mutex lock;
            std::uint32_t chunk_base = 0;
            std::uint32_t chunk_end = 0;
            std::uint32_t delta = 0;
            bool break_on_hit = false;
            bool pending_break = false;
            bool limit_reported = false;
            std::unordered_set<std::uint64_t> edge_seen;
            std::unordered_set<std::uint64_t> reloc_seen;
            std::unordered_set<std::uint32_t> tls_seen;
        };

        trap_state &state() {
            static trap_state s;
            return s;
        }

        bool env_flag(const char *name) {
            const char *value = std::getenv(name);
            return value && (std::strcmp(value, "1") == 0);
        }

        bool parse_field(const std::string &line, const char *key, std::uint32_t &out) {
            const std::string needle = std::string(key) + "=";
            const std::size_t pos = line.find(needle);

            if (pos == std::string::npos) {
                return false;
            }

            char *end = nullptr;
            const unsigned long value = std::strtoul(line.c_str() + pos + needle.size(), &end, 0);

            if (end == line.c_str() + pos + needle.size()) {
                return false;
            }

            out = static_cast<std::uint32_t>(value);
            return true;
        }

        bool in_chunk(const trap_state &s, const std::uint32_t addr) {
            return (addr >= s.chunk_base) && (addr < s.chunk_end);
        }

        std::uint32_t original_pc(const trap_state &s, const std::uint32_t pc) {
            return in_chunk(s, pc) ? (pc - s.delta) : 0xFFFFFFFF;
        }

        bool note_unique(trap_state &s, const std::size_t current_size) {
            if (current_size < MAX_UNIQUE_REPORTS) {
                return true;
            }

            if (!s.limit_reported) {
                s.limit_reported = true;
                LOG_ERROR(MEMORY, "OOT3D_TRAP report limit of {} unique hits reached", MAX_UNIQUE_REPORTS);
            }

            return false;
        }
    }

    bool enabled() {
        static const bool value = env_flag("OOT3D_TRAP_ENABLE");
        return value;
    }

    bool handle_marker(const std::string &line) {
        if (!enabled() || (line.compare(0, std::strlen(MARKER), MARKER) != 0)) {
            return false;
        }

        trap_state &s = state();
        const std::lock_guard<std::mutex> guard(s.lock);

        if (line.find(" off") != std::string::npos) {
            trace_edges = false;
            armed_image_end = 0;
            s.chunk_base = s.chunk_end = s.delta = 0;
            LOG_ERROR(MEMORY, "OOT3D_TRAP disarmed");
            return true;
        }

        std::uint32_t base = 0;
        std::uint32_t end = 0;
        std::uint32_t image_end = 0;
        std::uint32_t delta = 0;

        if (!parse_field(line, "base", base) || !parse_field(line, "end", end) || !parse_field(line, "img_end", image_end)
            || !parse_field(line, "delta", delta) || (end <= base) || (image_end <= ORIGINAL_IMAGE_BASE)
            || (delta != base - ORIGINAL_IMAGE_BASE)) {
            LOG_ERROR(MEMORY, "OOT3D_TRAP malformed marker ignored: {}", line);
            return false;
        }

        s.chunk_base = base;
        s.chunk_end = end;
        s.delta = delta;
        s.break_on_hit = env_flag("OOT3D_TRAP_BREAK");
        s.pending_break = false;
        s.limit_reported = false;
        s.edge_seen.clear();
        trace_edges = env_flag("OOT3D_TRACE_EDGES");
        s.reloc_seen.clear();
        s.tls_seen.clear();
        armed_image_end = image_end;

        LOG_ERROR(MEMORY, "OOT3D_TRAP armed base=0x{:08X} end=0x{:08X} img_end=0x{:08X} delta=0x{:08X} break={}",
            base, end, image_end, delta, s.break_on_hit ? 1 : 0);
        return true;
    }

    void record_edge(const std::uint32_t pc, const std::uint32_t target) {
        trap_state &s = state();
        const std::lock_guard<std::mutex> guard(s.lock);
        if (!in_chunk(s, pc) || !trace_edges) {
            return;
        }

        const std::uint64_t key = (static_cast<std::uint64_t>(pc) << 32) | target;
        if (!s.edge_seen.insert(key).second) {
            return;
        }
        if (s.edge_seen.size() > 32768) {
            trace_edges = false;
            LOG_ERROR(MEMORY, "OOT3D_EDGE limit reached");
            return;
        }
        LOG_INFO(MEMORY, "OOT3D_EDGE src=0x{:08X} dst=0x{:08X}", original_pc(s, pc), original_pc(s, target));
    }

    access_action check_access(const std::uint32_t addr, const std::uint32_t pc, const std::uint32_t lr,
        const access_kind kind, const bool mapped) {
        trap_state &s = state();
        const std::lock_guard<std::mutex> guard(s.lock);

        if (!in_range(addr) || in_chunk(s, addr)) {
            return action_normal;
        }

        // Mapped pages above the null-trap region may belong to an ordinary chunk;
        // only guest code touching them is suspect.
        if (mapped && (kind != access_exec) && !in_chunk(s, pc)) {
            return action_skip_tlb;
        }

        const std::uint64_t key = (static_cast<std::uint64_t>(pc) << 32) | addr;

        if ((s.reloc_seen.count(key) == 0) && note_unique(s, s.reloc_seen.size())) {
            s.reloc_seen.insert(key);
            LOG_ERROR(MEMORY, "MISSED_RELOC guest_pc=0x{:08X} orig_pc=0x{:08X} lr=0x{:08X} addr=0x{:08X} is_write={}",
                pc, original_pc(s, pc), lr, addr, static_cast<int>(kind));
        }

        if (!s.break_on_hit) {
            return action_skip_tlb;
        }

        s.pending_break = true;
        return action_fault;
    }

    void check_tls_read(const std::uint32_t pc, const std::uint32_t lr) {
        trap_state &s = state();
        const std::lock_guard<std::mutex> guard(s.lock);

        if (!armed_image_end || !in_chunk(s, pc) || s.tls_seen.count(pc)) {
            return;
        }

        if (note_unique(s, s.tls_seen.size())) {
            s.tls_seen.insert(pc);
            LOG_ERROR(MEMORY, "MISSED_TLS guest_pc=0x{:08X} orig_pc=0x{:08X} lr=0x{:08X}", pc, original_pc(s, pc), lr);
        }
    }

    bool take_pending_break() {
        trap_state &s = state();
        const std::lock_guard<std::mutex> guard(s.lock);

        const bool result = s.pending_break;
        s.pending_break = false;

        return result;
    }
}
