// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// A model of the caches of an ARM11, fed by the dyncom interpreter of a build
// with EKA2L1_CACHE_MODEL. Counts instructions and misses per address of the
// code between two frame markers and writes them as text:
//   EKA2L1_CACHE_OUT=file EKA2L1_CACHE_FRAMES=first:last
//   EKA2L1_CACHE_MARK='melonDS mark f='
#ifdef EKA2L1_CACHE_MODEL
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>

namespace eka2l1::arm {
    template <unsigned Sets, unsigned Ways, unsigned Shift>
    struct model_cache {
        std::uint32_t tags[Sets][Ways]{};
        std::uint8_t next[Sets]{};
        bool touch(std::uint32_t address, bool allocate = true) {
            const std::uint32_t tag = (address >> Shift) + 1, set = (address >> Shift) % Sets;
            for (unsigned i = 0; i < Ways; ++i)
                if (tags[set][i] == tag)
                    return true;
            if (allocate) {
                tags[set][next[set]] = tag;
                next[set] = (next[set] + 1) % Ways;
            }
            return false;
        }
    };
    struct cache_model {
        struct counts {
            std::uint32_t instructions = 0, fetch = 0, read = 0, write = 0, tlb = 0;
        };
        // ARM1176: 16 KB each, four ways of 32 bytes. The main TLB has two ways.
        model_cache<128, 4, 5> code, data;
        model_cache<32, 2, 12> tlb;
        std::unordered_map<std::uint32_t, counts> places, pages;
        counts *place = nullptr;
        std::uint32_t line = 0, burst = 0;
        int first = 0, last = 0;
        bool on = false;
        std::string mark, path;

        static cache_model &get() {
            static cache_model model;
            return model;
        }
        cache_model() {
            const char *range = std::getenv("EKA2L1_CACHE_FRAMES"), *file = std::getenv("EKA2L1_CACHE_OUT"),
                       *text = std::getenv("EKA2L1_CACHE_MARK");
            if (range && file && std::sscanf(range, "%d:%d", &first, &last) == 2)
                path = file;
            mark = text ? text : "melonDS mark f=";
        }
        void marker(std::string_view text) {
            if (path.empty() || text.substr(0, mark.size()) != mark)
                return;
            const int frame = std::atoi(std::string(text.substr(mark.size())).c_str());
            if (frame == first)
                on = true;
            if (frame == last && on) {
                on = false;
                std::FILE *f = std::fopen(path.c_str(), "w");
                for (const auto &[pc, c] : places)
                    std::fprintf(f, "%x %u %u %u %u %u\n", pc, c.instructions, c.fetch, c.read, c.write, c.tlb);
                for (const auto &[page, c] : pages)
                    std::fprintf(f, "page %x %u %u %u\n", page, c.read, c.write, c.tlb);
                std::fclose(f);
            }
        }
        void step(std::uint32_t pc) {
            if (!on)
                return;
            place = &places[pc & ~3u];
            ++place->instructions;
            if (pc >> 5 != line) {
                line = pc >> 5;
                place->fetch += !code.touch(pc);
                place->tlb += !tlb.touch(pc);
            }
        }
        void load(std::uint32_t address) {
            if (!on || !place)
                return;
            const bool hit = data.touch(address), mapped = tlb.touch(address);
            if (hit && mapped)
                return;
            auto &p = pages[address >> 12];
            place->read += !hit, p.read += !hit;
            place->tlb += !mapped, p.tlb += !mapped;
        }
        // Misses go to the write buffer, which joins those of a line.
        void store(std::uint32_t address) {
            if (!on || !place)
                return;
            const bool hit = data.touch(address, false) || address >> 5 == burst, mapped = tlb.touch(address);
            burst = address >> 5;
            if (hit && mapped)
                return;
            auto &p = pages[address >> 12];
            place->write += !hit, p.write += !hit;
            place->tlb += !mapped, p.tlb += !mapped;
        }
    };
}
#define CACHE_LOAD(a) eka2l1::arm::cache_model::get().load(a)
#define CACHE_STORE(a) eka2l1::arm::cache_model::get().store(a)
#define CACHE_STEP(pc) eka2l1::arm::cache_model::get().step(pc)
#else
#define CACHE_LOAD(a) ((void)0)
#define CACHE_STORE(a) ((void)0)
#define CACHE_STEP(pc) ((void)0)
#endif
