// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// A model of the caches of an ARM11, fed by the dyncom interpreter of a build
// with EKA2L1_CACHE_MODEL. Counts instructions and misses per address of the
// code between two frame markers and writes them as text:
//   EKA2L1_CACHE_OUT=file EKA2L1_CACHE_FRAMES=first:last
//   EKA2L1_CACHE_MARK='melonDS mark f=' EKA2L1_CACHE_WAYS=1..16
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
        unsigned ways = Ways;
        bool touch(std::uint32_t address, bool allocate = true) {
            const std::uint32_t tag = (address >> Shift) + 1, set = (address >> Shift) % Sets;
            for (unsigned i = 0; i < ways; ++i)
                if (tags[set][i] == tag)
                    return true;
            if (allocate) {
                tags[set][next[set]] = tag;
                next[set] = (next[set] + 1) % ways;
            }
            return false;
        }
    };
    struct cache_model {
        struct counts {
            std::uint32_t instructions = 0, fetch = 0, read = 0, write = 0, tlb = 0;
            // Misses of the second level: reads by the code, the data and the
            // table walk, lines written in part and lines written whole.
            std::uint32_t fetch2 = 0, read2 = 0, walk2 = 0, part2 = 0, whole2 = 0;
        };
        // Nokia 808, measured: 32 KB each, four ways of 32 bytes. The main TLB
        // has two ways. The second level holds 256 KB and is looked up by
        // physical address, for which the pages are scattered here.
        model_cache<256, 4, 5> code, data;
        model_cache<512, 16, 5> second;
        model_cache<32, 2, 12> tlb;
        std::unordered_map<std::uint32_t, counts> places, pages;
        counts *place = nullptr;
        std::uint32_t line = 0, burst = 0, written = 0;
        counts *writer = nullptr; // of a burst that missed the second level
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
            // The GPU shares the second level: give the program fewer ways.
            if (const char *ways = std::getenv("EKA2L1_CACHE_WAYS"))
                second.ways = std::atoi(ways);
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
                    std::fprintf(f, "%x %u %u %u %u %u %u %u %u %u %u\n", pc, c.instructions, c.fetch, c.read, c.write, c.tlb,
                        c.fetch2, c.read2, c.walk2, c.part2, c.whole2);
                for (const auto &[page, c] : pages)
                    std::fprintf(f, "page %x %u %u %u\n", page, c.read, c.write, c.tlb);
                std::fclose(f);
            }
        }
        bool touch_second(std::uint32_t address) {
            std::uint32_t page = (address >> 12) * 0x9E3779B1u;
            page ^= page >> 15;
            return second.touch((page << 12) | (address & 0xFFF));
        }
        bool translate(counts &c, std::uint32_t address) {
            if (tlb.touch(address))
                return true;
            ++c.tlb;
            // Entries of the second-level page table, four bytes each.
            c.walk2 += !touch_second(0xC0000000u + (address >> 12) * 4);
            return false;
        }
        void end_burst() {
            if (writer)
                ++(written == 0xFF ? writer->whole2 : writer->part2);
            writer = nullptr;
            written = 0;
        }
        void step(std::uint32_t pc) {
            if (!on)
                return;
            place = &places[pc & ~3u];
            ++place->instructions;
            if (pc >> 5 != line) {
                line = pc >> 5;
                translate(*place, pc);
                if (!code.touch(pc)) {
                    ++place->fetch;
                    place->fetch2 += !touch_second(pc);
                }
            }
        }
        void load(std::uint32_t address) {
            if (!on || !place)
                return;
            const bool mapped = translate(*place, address), hit = data.touch(address);
            if (hit && mapped)
                return;
            auto &p = pages[address >> 12];
            p.tlb += !mapped;
            if (!hit) {
                ++place->read;
                const bool missed = !touch_second(address);
                place->read2 += missed, p.read += missed;
            }
        }
        // Misses go to the write buffer, which joins those of a line. The first
        // level does not take in lines for a write.
        void store(std::uint32_t address) {
            if (!on || !place)
                return;
            const bool mapped = translate(*place, address);
            if (!mapped)
                ++pages[address >> 12].tlb;
            if (data.touch(address, false))
                return;
            if (address >> 5 != burst) {
                end_burst();
                burst = address >> 5;
                ++place->write;
                if (!touch_second(address)) {
                    writer = place;
                    ++pages[address >> 12].write;
                }
            }
            written |= 1u << (address >> 2 & 7);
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
