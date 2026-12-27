// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <map>
#include <string_view>
#include <unordered_map>
#include <tuple>

namespace eka2l1::arm {
    // A JIT can be reused across processes. Counters are per CPU and the
    // gate follows the current filtered thread and its frame interval.
    struct block_meter {
        using key = std::tuple<std::uint32_t, bool, std::size_t, bool>;
        std::map<key, std::uint64_t> hits;
        std::uint8_t enabled = 0;

        // Generated code holds addresses of map values. Clear only the
        // contents when selecting a new interval, never the nodes.
        void reset() {
            for (auto &entry : hits)
                entry.second = 0;
        }
        std::uint64_t slots() const {
            std::uint64_t total = 0;
            for (const auto &[k, n] : hits)
                total += n * std::get<2>(k);
            return total;
        }
    };

    // The default Dynarmic cost is one tick per ARM/Thumb instruction slot.
    // This includes failed predicates, and *already includes* the instruction
    // handed to InterpreterFallback. Scheduler accounting stays independent.
    struct instruction_meter {
        std::uint64_t slots = 0, fallback = 0, svc = 0, dispatches = 0;
        bool count_blocks = false, count_svcs = false;
        std::unordered_map<std::uint64_t, std::uint64_t> svcs; // By number << 32 | caller.
        std::uint32_t code_base = 0, code_size = 0;
        block_meter *blocks = nullptr;
        void (*on_present)(void *, std::string_view) = nullptr;
        void *owner = nullptr;
        static inline thread_local instruction_meter *active = nullptr;

        static void present(std::string_view marker = {}) {
            if (active && active->on_present)
                active->on_present(active->owner, marker);
        }
    };
}
