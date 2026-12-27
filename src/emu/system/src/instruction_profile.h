// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cpu/arm_profile.h>
#include <kernel/codeseg.h>
#include <kernel/process.h>
#include <kernel/thread.h>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <ctime>
#include <cstdlib>
#include <fstream>
#include <map>
#include <thread>

namespace eka2l1 {
    // Limits the guest to the speed of a phone: EKA2L1_ARM_MIPS=284 is the
    // rate measured on a Nokia 808. High level services and the GPU stay free.
    class phone_pace {
        using clock = std::chrono::steady_clock;
        double ns_per_slot = 0;
        clock::time_point due = clock::now(), waiting;

    public:
        phone_pace() {
            const char *rate = std::getenv("EKA2L1_ARM_MIPS");
            const double mips = rate ? std::atof(rate) : 0;
            if (mips > 0) ns_per_slot = 1000.0 / mips;
        }
        bool enabled() const { return ns_per_slot > 0; }
        // Short enough that a woken thread of higher priority waits little.
        std::uint32_t limit(std::uint32_t budget) const {
            return enabled() ? std::min<std::uint32_t>(budget, static_cast<std::uint32_t>(200000 / ns_per_slot)) : budget;
        }
        void ran(std::uint32_t slots) {
            const auto now = clock::now();
            // Translation makes the host late; it may catch up a little.
            due = std::max(due, now - std::chrono::milliseconds(100)) + std::chrono::nanoseconds(static_cast<std::int64_t>(slots * ns_per_slot));
            if (due - now > std::chrono::microseconds(150))
                std::this_thread::sleep_until(due);
        }
        void idle_begins() { waiting = clock::now(); }
        void idle_ends() {
            const auto idle = clock::now() - waiting;
            if (idle > std::chrono::microseconds(20)) due += idle;
        }
    };

    // Opt-in, emulation-thread only. Never changes the scheduling quantum.
    // Capture cumulative counters at a window swap, including the native
    // clock readings from that instant. The current SVC's block is charged
    // by Dynarmic *after* the callback, in the following window.
    class instruction_profile {
        using u64 = std::uint64_t;
        struct task {
            u64 swaps = 0;
            std::uint32_t base = 0, size = 0, uid = 0;
            std::map<u64, arm::instruction_meter> threads;
        };
        std::map<u64, task> tasks;
        std::ofstream output, samples, blocks;
        std::string prefix;
        std::uint32_t filter = 0, app = 0;
        u64 pid = 0, tid = 0;
        task *running = nullptr;
        u64 first = 0, last = 0, selected_pid = 0, initial_slots = 0;

        // Cumulative rows of every process, each EKA2L1_ARM_PERIOD ms.
        std::chrono::milliseconds period{ 0 };
        std::chrono::steady_clock::time_point next_period;
        std::ofstream frames, stacks;
        std::string svc_file;
        std::uint32_t stack_period = 0, stack_count = 0;
        kernel::process *running_process = nullptr;

        // One record: pid, tid, ns (u64), r0-r15, size, then the top of the stack.
        void write_stack(arm::core *cpu) {
            std::uint32_t words[21] = { std::uint32_t(pid), std::uint32_t(tid) };
            const u64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            words[2] = std::uint32_t(now);
            words[3] = std::uint32_t(now >> 32);
            for (std::size_t i = 0; i < 16; ++i) words[4 + i] = cpu->get_reg(i);
            words[19] = cpu->get_pc();
            std::string data;
            for (std::uint32_t at = words[17] & ~3u, end = at + 0x18000; at < end;) {
                const std::uint32_t size = std::min(end, (at | 0xFFF) + 1) - at;
                auto *memory = static_cast<char *>(running_process->get_ptr_on_addr_space(at));
                if (!memory) break;
                data.append(memory, size);
                at += size;
            }
            words[20] = std::uint32_t(data.size());
            stacks.write(reinterpret_cast<char *>(words), sizeof(words));
            stacks.write(data.data(), data.size());
        }
        void write_all() {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_period) return;
            next_period = now + period;
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            for (const auto &[id, t] : tasks)
                for (const auto &[thread, c] : t.threads)
                    output << t.uid << ',' << id << ',' << thread << ",0," << t.swaps << ',' << ns << ",0,0," << c.slots << ','
                           << c.fallback << ',' << c.svc << ',' << c.dispatches << ',' << t.base << ',' << t.size << '\n';
            output.flush();
            if (samples.is_open()) {
                samples.flush();
                std::ofstream svcs(svc_file, std::ios::trunc);
                for (const auto &[id, t] : tasks)
                    for (const auto &[thread, c] : t.threads)
                        for (const auto &[key, n] : c.svcs)
                            svcs << id << ',' << thread << ',' << (key >> 32) << ',' << std::uint32_t(key) << ',' << n << '\n';
            }
        }

        void block_boundary(u64 frame) {
            auto *meter = arm::instruction_meter::active;
            if (!blocks.is_open() || !meter || !meter->blocks)
                return;
            auto &profile = *meter->blocks;
            if ((frame + 1 != first || selected_pid) && (frame != last || pid != selected_pid))
                return;
            u64 slots = 0;
            for (const auto &entry : running->threads)
                slots += entry.second.slots;
            if (frame + 1 == first) {
                profile.reset();
                selected_pid = pid;
                initial_slots = slots;
                profile.enabled = meter->count_blocks = true;
                return;
            }
            profile.enabled = meter->count_blocks = false;
            // Include a control row so the offline analyzer can compare
            // the block histogram with the independent AddTicks total.
            blocks << pid << ',' << first << ',' << last << ",0,0,0,0," << (slots - initial_slots) << '\n';
            for (const auto &[key, hits] : profile.hits) {
                if (!hits)
                    continue;
                auto [pc, thumb, ticks, failed] = key;
                blocks << pid << ',' << first << ',' << last << ',' << pc << ',' << thumb
                       << ',' << ticks << ',' << failed << ',' << hits << '\n';
            }
            blocks.flush();
            selected_pid = 0;
        }

        static u64 cpu_ns(bool thread) {
#if defined(CLOCK_THREAD_CPUTIME_ID) && defined(CLOCK_PROCESS_CPUTIME_ID)
            timespec t{};
            if (!clock_gettime(thread ? CLOCK_THREAD_CPUTIME_ID : CLOCK_PROCESS_CPUTIME_ID, &t))
                return u64(t.tv_sec) * 1000000000 + t.tv_nsec;
#endif
            return 0; // CPU clocks unavailable
        }
        void publish(std::string_view marker) {
            u64 frame = running->swaps + 1;
            if (period.count()) {
                if (!marker.empty()) return;
                running->swaps = frame;
                u64 slots = 0;
                for (const auto &entry : running->threads) slots += entry.second.slots;
                frames << app << ',' << pid << ',' << tid << ',' << std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count() << ',' << slots << std::endl;
                return;
            }
            if (prefix.empty()) {
                if (!marker.empty()) return;
            } else {
                if (marker.empty() || marker.substr(0, prefix.size()) != prefix) return;
                marker.remove_prefix(prefix.size());
                if (std::from_chars(marker.data(), marker.data() + marker.size(), frame).ec != std::errc{})
                    return;
            }
            using namespace std::chrono;
            const auto now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
            const auto thread_ns = cpu_ns(true), process_ns = cpu_ns(false);
            running->swaps = frame;
            if (first)
                block_boundary(frame);
            for (const auto &[id, c] : running->threads) {
                output << app << ',' << pid << ',' << id << ',' << tid << ',' << running->swaps << ','
                       << now << ',' << thread_ns << ',' << process_ns << ',' << c.slots << ','
                       << c.fallback << ',' << c.svc << ',' << c.dispatches << ','
                       << running->base << ',' << running->size << '\n';
            }
            if (!(running->swaps % 30) || !prefix.empty()) {
                output.flush();
                if (samples.is_open()) samples.flush();
            }
        }

    public:
        instruction_profile() {
            const char *file = std::getenv("EKA2L1_ARM_PROFILE");
            if (!file || !*file) return;
            if (auto *uid = std::getenv("EKA2L1_ARM_UID"))
                filter = static_cast<std::uint32_t>(std::strtoul(uid, nullptr, 0));
            if (auto *text = std::getenv("EKA2L1_ARM_MARK"))
                prefix = text;
            output.open(file, std::ios::out | std::ios::app);
            if (!output.is_open()) return;
            if (!output.tellp())
                output << "uid,pid,tid,present_tid,frame,wall_ns,thread_ns,process_ns,slots,fallback,svc,quanta,code_base,code_size\n";
            if (const char *text = std::getenv("EKA2L1_ARM_PERIOD"); text && std::atoi(text) > 0) {
                period = std::chrono::milliseconds(std::atoi(text));
                frames.open(std::string(file) + ".frames", std::ios::out | std::ios::app);
            }
#if defined(__aarch64__)
            if (const char *range = std::getenv("EKA2L1_ARM_BLOCKS"); range && !prefix.empty()) {
                const std::string_view text(range);
                const auto end = range + text.size();
                const auto start = std::from_chars(range, end, first);
                if (start.ec == std::errc{} && start.ptr != end && *start.ptr == ':' && first) {
                    const auto stop = std::from_chars(start.ptr + 1, end, last);
                    if (stop.ec == std::errc{} && stop.ptr == end && last >= first) {
                        blocks.open(std::string(file) + ".blocks", std::ios::out | std::ios::app);
                        if (blocks.is_open() && !blocks.tellp())
                            blocks << "pid,start,end,pc,thumb,ticks,failed,hits\n";
                    }
                }
            }
#endif
            if (std::getenv("EKA2L1_ARM_SAMPLE")) {
                svc_file = std::string(file) + ".svcs";
                samples.open(std::string(file) + ".pcs", std::ios::out | std::ios::app);
                if (samples.is_open() && !samples.tellp())
                    samples << "pid,tid,frame,pc,slots\n";
                if (const char *every = std::getenv("EKA2L1_ARM_STACKS"); every && std::atoi(every) > 0) {
                    stack_period = std::atoi(every);
                    stacks.open(std::string(file) + ".stacks", std::ios::binary | std::ios::app);
                }
            }
        }
        bool enabled() const { return output.is_open(); }

        void begin(kernel::thread *thread) {
            auto *process = thread->owning_process();
            if (!process || (filter && filter != process->get_uid())) return;
            app = process->get_uid();
            pid = process->unique_id();
            tid = thread->unique_id();
            running = &tasks[pid];
            running_process = process;
            running->uid = app;
            if (!running->size) {
                if (auto seg = process->get_codeseg()) {
                    running->base = seg->get_code_run_addr(process);
                    running->size = seg->get_code_size();
                }
            }
            auto &meter = running->threads[tid];
            meter.count_blocks = selected_pid && selected_pid == pid;
            meter.count_svcs = samples.is_open();
            meter.code_base = running->base;
            meter.code_size = running->size;
            meter.owner = this;
            meter.on_present = [](void *p, std::string_view marker) {
                static_cast<instruction_profile *>(p)->publish(marker);
            };
            ++meter.dispatches;
            arm::instruction_meter::active = &meter;
        }
        void end(arm::core *cpu, std::uint32_t budget, std::uint32_t executed) {
            if (!running) return;
            // Only sample exhaustion of the original budget. Sampling SVC
            // stops instead would disproportionately select syscall veneers.
            const bool sampled = samples.is_open() && budget && executed >= budget;
            if (sampled && stack_period && ++stack_count % stack_period == 0)
                write_stack(cpu);
            if (sampled)
                samples << pid << ',' << tid << ',' << (running->swaps + 1) << ',' << cpu->get_pc()
                        << ',' << arm::instruction_meter::active->slots << '\n';
            arm::instruction_meter::active->blocks = nullptr;
            arm::instruction_meter::active = nullptr;
            running = nullptr;
            if (period.count()) write_all();
        }
    };
}
