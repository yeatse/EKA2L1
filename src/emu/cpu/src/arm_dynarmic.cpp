/*
 * Copyright (c) 2018 EKA2L1 Team.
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

#include <common/algorithm.h>
#include <common/configure.h>
#include <common/log.h>

#include <cpu/arm_dynarmic.h>
#include <cpu/arm_profile.h>
#include <cpu/arm_utils.h>

#include <dynarmic/interface/A32/coprocessor.h>
#include <cstdio>
#include <cstdlib>
#include <set>

namespace eka2l1::arm {
#if defined(EKA2L1_DYNCOM_DIFFTEST)
    static std::uint64_t g_interpreter_fallback_insts = 0;

    void dynarmic_note_interpreter_fallback_for_test(const std::size_t num_insts) {
        g_interpreter_fallback_insts += num_insts;
    }

    void dynarmic_reset_interpreter_fallback_for_test() {
        g_interpreter_fallback_insts = 0;
    }

    std::uint64_t dynarmic_interpreter_fallback_for_test() {
        return g_interpreter_fallback_insts;
    }
#endif

    class dynarmic_core_cp15 : public Dynarmic::A32::Coprocessor {
        std::uint32_t uprw;
        std::uint32_t uro;
        std::uint32_t data_sync_barrier;
        std::uint32_t data_memory_barrier;

    public:
        using coproc_reg = Dynarmic::A32::CoprocReg;

        explicit dynarmic_core_cp15()
            : uprw(0)
            , uro(0)
            , data_sync_barrier(0)
            , data_memory_barrier(0) {
        }

        ~dynarmic_core_cp15() override {
        }

        void set_uprw(const std::uint32_t uprw_val) {
            uprw = uprw_val;
        }

        const std::uint32_t get_uprw() const {
            return uprw;
        }

        std::optional<Callback> CompileInternalOperation(bool two, unsigned opc1, coproc_reg CRd,
            coproc_reg CRn, coproc_reg CRm,
            unsigned opc2) override {
            return std::nullopt;
        }

        CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, coproc_reg CRn,
            coproc_reg CRm, unsigned opc2) override {
            if (!two && (CRn == coproc_reg::C7) && (opc1 == 0) && (CRm == coproc_reg::C10)) {
                switch (opc2) {
                case 4:
                    return &data_sync_barrier;
                case 5:
                    return &data_memory_barrier;
                default:
                    return CallbackOrAccessOneWord{};
                }
            }

            return CallbackOrAccessOneWord{};
        }

        CallbackOrAccessTwoWords CompileSendTwoWords(bool two, unsigned opc, coproc_reg CRm) override {
            return CallbackOrAccessTwoWords{};
        }

        CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, coproc_reg CRn, coproc_reg CRm,
            unsigned opc2) override {
            if (!two && (CRn == coproc_reg::C13) && (CRm == coproc_reg::C0) && (opc1 == 0) && (opc2 == 3)) {
                return &uro;
            }
            if ((CRn == coproc_reg::C13) && (CRm == coproc_reg::C0) && (opc1 == 0) && (opc2 == 2)) {
                return &uprw;
            }

            return CallbackOrAccessOneWord{};
        }

        CallbackOrAccessTwoWords CompileGetTwoWords(bool two, unsigned opc, coproc_reg CRm) override {
            return CallbackOrAccessTwoWords{};
        }

        std::optional<Callback> CompileLoadWords(bool two, bool long_transfer, coproc_reg CRd,
            std::optional<std::uint8_t> option) override {
            return std::nullopt;
        }

        std::optional<Callback> CompileStoreWords(bool two, bool long_transfer, coproc_reg CRd,
            std::optional<std::uint8_t> option) override {
            return std::nullopt;
        }
    };

    class dynarmic_core_callback : public Dynarmic::A32::UserCallbacks {
        std::shared_ptr<dynarmic_core_cp15> cp15;

        dynarmic_core &parent;
        std::uint64_t interpreted;

        core::thread_context temp_context;

    public:
        std::unique_ptr<block_meter> blocks;
        std::unique_ptr<std::FILE, decltype(&std::fclose)> host_map{ nullptr, &std::fclose };
        std::uint32_t code_low = 0, code_high = 0;
        Dynarmic::A32::BlockProfile profiler{};

        void configure_blocks(Dynarmic::A32::UserConfig &config) {
#if defined(__aarch64__)
            profiler.context = this;
            if (const char *path = std::getenv("EKA2L1_ARM_MAP"); path && *path) {
                // Maps contain local code addresses. Never clobber an
                // existing capture or mix translations from two cores.
                if (const char *range = std::getenv("EKA2L1_ARM_MAP_CODE"))
                    std::sscanf(range, "%x-%x", &code_low, &code_high);
                host_map.reset(std::fopen(path, "wx"));
                if (host_map) {
                    std::setvbuf(host_map.get(), nullptr, _IOLBF, BUFSIZ);
                    std::fputs("host_pc,bytes,descriptor\n", host_map.get());
                    profiler.emitted = [](void *context, std::uint64_t location,
                                           std::uintptr_t pc, std::size_t size) {
                        auto *self = static_cast<dynarmic_core_callback *>(context);
                        std::fprintf(self->host_map.get(), "%llx,%zu,%llx",
                            static_cast<unsigned long long>(pc), size, static_cast<unsigned long long>(location));
                        // Optional diagnostics for one guest range: the
                        // first guest words and the emitted host code.
                        const auto guest = static_cast<std::uint32_t>(location);
                        if (guest >= self->code_low && guest < self->code_high) {
                            std::fputc(',', self->host_map.get());
                            for (std::uint32_t i = 0; i < 24; ++i) {
                                const auto word = self->MemoryReadCode(guest + 4 * i);
                                std::fprintf(self->host_map.get(), "%08x", word ? *word : 0u);
                            }
                            std::fputc(',', self->host_map.get());
                            const auto *bytes = reinterpret_cast<const std::uint8_t *>(pc);
                            for (std::size_t i = 0; i < size; ++i)
                                std::fprintf(self->host_map.get(), "%02x", bytes[i]);
                        }
                        std::fputc('\n', self->host_map.get());
                    };
                    config.block_profile = &profiler;
                } else {
                    std::perror("EKA2L1_ARM_MAP");
                }
            }
            if (!std::getenv("EKA2L1_ARM_BLOCKS"))
                return;
            blocks = std::make_unique<block_meter>();
            profiler.enabled = &blocks->enabled;
            profiler.counter = [](void *context, std::uint64_t location, std::size_t ticks, bool failed) {
                // A32 location descriptors encode PC and the Thumb bit
                // in bits 0..31 and 32 respectively. Aggregate FP modes.
                auto &counts = static_cast<dynarmic_core_callback *>(context)->blocks->hits;
                return &counts[{ static_cast<std::uint32_t>(location), bool((location >> 32) & 1), ticks, failed }];
            };
            config.block_profile = &profiler;
#endif
        }

        void select_blocks() {
            if (blocks) {
                auto *meter = instruction_meter::active;
                if (meter)
                    meter->blocks = blocks.get();
                blocks->enabled = meter && meter->count_blocks;
            }
        }

        explicit dynarmic_core_callback(dynarmic_core &parent, std::shared_ptr<dynarmic_core_cp15> cp15)
            : cp15(cp15)
            , parent(parent)
            , interpreted(0) {}

        std::shared_ptr<dynarmic_core_cp15> shared_cp15() {
            return cp15;
        }

        dynarmic_core_cp15 *get_cp15() {
            return cp15.get();
        }

        /**
         * @brief Raise access violation and get feedback on whether we should reaccess the address again.
         * 
         * @param addr          Address where the violation happens.
         * @param is_read       True if the raised exception is from an invalid read. Otherwise, it's from an invalid write.
         * 
         * @returns True if the handler fixed the violation and a re-read/re-write should be reissued.
         */
        bool raise_invalid_access_and_get_feedback(const Dynarmic::A32::VAddr addr, const bool is_read) {
            const bool again = parent.exception_handler(is_read ? exception_type_access_violation_read : exception_type_access_violation_write, addr);
            if (parent.abort.pending)
                parent.jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
            return again;
        }

        // Diagnostic mode: report accesses which ARM11 hardware may fault.
        std::set<std::uint64_t> strict_seen;
        bool strict() const {
            static const bool on = std::getenv("EKA2L1_ARM_STRICT") != nullptr;
            return on;
        }
        void note(const Dynarmic::A32::VAddr addr, const unsigned bytes, const bool write) {
            if (!strict())
                return;
            const bool unaligned = addr & (std::min(bytes, 4u) - 1);
            const bool low = addr < 0x1000;
            const bool code = write && parent.is_read_only && parent.is_read_only(addr & ~3u);
            if (!unaligned && !code && !low)
                return;
            const std::uint32_t block = parent.jit->Regs()[15];
            if (strict_seen.size() < 4000 && strict_seen.insert((std::uint64_t(block) << 8) | (bytes << 4) | (write << 2) | (code << 1) | low).second)
                std::fprintf(stderr, "ARMSTRICT block=%08x t=%d lr=%08x addr=%08x bytes=%u write=%d ro=%d low=%d\n",
                    block, int((parent.jit->Cpsr() >> 5) & 1), parent.jit->Regs()[14], addr, bytes, write, code, low);
        }

        bool handle_read_status(const bool status, const Dynarmic::A32::VAddr addr) {
            if (!status) {
                return raise_invalid_access_and_get_feedback(addr, true);
            }

            return false;
        }

        bool handle_write_status(const bool status, const Dynarmic::A32::VAddr addr) {
            if (!status) {
                return raise_invalid_access_and_get_feedback(addr, false);
            }

            return false;
        }

        std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr addr) override {
            std::uint32_t code_result = 0;

            bool status = parent.read_code(addr, &code_result);
            if (handle_read_status(status, addr)) {
                status = parent.read_code(addr, &code_result);
            }

            return status ? std::make_optional<std::uint32_t>(code_result) : std::nullopt;
        }

        uint8_t MemoryRead8(Dynarmic::A32::VAddr addr) override {
            note(addr, 1, false);
            std::uint8_t ret = 0;
            if (handle_read_status(parent.read_8bit(addr, &ret), addr)) {
                parent.read_8bit(addr, &ret);
            }

            return ret;
        }

        uint16_t MemoryRead16(Dynarmic::A32::VAddr addr) override {
            note(addr, 2, false);
            std::uint16_t ret = 0;
            if (handle_read_status(parent.read_16bit(addr, &ret), addr)) {
                parent.read_16bit(addr, &ret);
            }

            return ret;
        }

        bool IsReadOnlyMemory(Dynarmic::A32::VAddr addr) override {
            return parent.is_read_only && parent.is_read_only(addr);
        }

        uint32_t MemoryRead32(Dynarmic::A32::VAddr addr) override {
            note(addr, 4, false);
            if ((addr & 3) && parent.exact_aborts) {
                // Which instruction it is shows after the block has stopped.
                parent.abort = { true, false, true, addr };
                parent.jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
                return 0;
            }
            std::uint32_t ret = 0;
            if (handle_read_status(parent.read_32bit(addr, &ret), addr)) {
                parent.read_32bit(addr, &ret);
            }

            return ret;
        }

        uint64_t MemoryRead64(Dynarmic::A32::VAddr addr) override {
            note(addr, 8, false);
            std::uint64_t ret = 0;
            if (handle_read_status(parent.read_64bit(addr, &ret), addr)) {
                parent.read_64bit(addr, &ret);
            }

            return ret;
        }

        void MemoryWrite8(Dynarmic::A32::VAddr addr, uint8_t value) override {
            note(addr, 1, true);
            if (handle_write_status(parent.write_8bit(addr, &value), addr)) {
                parent.write_8bit(addr, &value);
            }
        }

        void MemoryWrite16(Dynarmic::A32::VAddr addr, uint16_t value) override {
            note(addr, 2, true);
            if (handle_write_status(parent.write_16bit(addr, &value), addr)) {
                parent.write_16bit(addr, &value);
            }
        }

        void MemoryWrite32(Dynarmic::A32::VAddr addr, uint32_t value) override {
            note(addr, 4, true);
            if (handle_write_status(parent.write_32bit(addr, &value), addr)) {
                parent.write_32bit(addr, &value);
            }
        }

        void MemoryWrite64(Dynarmic::A32::VAddr addr, uint64_t value) override {
            note(addr, 8, true);
            if (handle_write_status(parent.write_64bit(addr, &value), addr)) {
                parent.write_64bit(addr, &value);
            }
        }

        bool MemoryWriteExclusive8(Dynarmic::A32::VAddr addr, std::uint8_t value, std::uint8_t expected) override {
            return parent.exclusive_write_8bit(addr, value, expected);
        }

        bool MemoryWriteExclusive16(Dynarmic::A32::VAddr addr, std::uint16_t value, std::uint16_t expected) override {
            return parent.exclusive_write_16bit(addr, value, expected);
        }

        bool MemoryWriteExclusive32(Dynarmic::A32::VAddr addr, std::uint32_t value, std::uint32_t expected) override {
            return parent.exclusive_write_32bit(addr, value, expected);
        }

        bool MemoryWriteExclusive64(Dynarmic::A32::VAddr addr, std::uint64_t value, std::uint64_t expected) override {
            return parent.exclusive_write_64bit(addr, value, expected);
        }

        void InterpreterFallback(Dynarmic::A32::VAddr addr, size_t num_insts) override {
#if defined(EKA2L1_DYNCOM_DIFFTEST)
            // The differential harness uses dynarmic as an independent oracle for
            // dyncom. Any instruction that lands here is executed by dynarmic's
            // *embedded dyncom*, so the case degenerates into dyncom-vs-dyncom and
            // proves nothing. Count it so the harness can reject those cases
            // instead of scoring them as agreement.
            dynarmic_note_interpreter_fallback_for_test(num_insts);
#endif
            if (!parent.interpreter_callback_inited) {
                parent.interpreter.read_code = parent.read_code;
                parent.interpreter.read_8bit = parent.read_8bit;
                parent.interpreter.read_16bit = parent.read_16bit;
                parent.interpreter.read_32bit = parent.read_32bit;
                parent.interpreter.read_64bit = parent.read_64bit;

                parent.interpreter.write_8bit = parent.write_8bit;
                parent.interpreter.write_16bit = parent.write_16bit;
                parent.interpreter.write_32bit = parent.write_32bit;
                parent.interpreter.write_64bit = parent.write_64bit;

                parent.interpreter.exception_handler = parent.exception_handler;
                parent.interpreter.exclusive_write_8bit = parent.exclusive_write_8bit;
                parent.interpreter.exclusive_write_16bit = parent.exclusive_write_16bit;
                parent.interpreter.exclusive_write_32bit = parent.exclusive_write_32bit;
                parent.interpreter.exclusive_write_64bit = parent.exclusive_write_64bit;
                parent.interpreter_callback_inited = true;
            }

            parent.save_context(temp_context);
            parent.interpreter.load_context(temp_context);

            parent.interpreter.run(num_insts);
            parent.interpreter.save_context(temp_context);
            parent.load_context(temp_context);

            if (auto *meter = instruction_meter::active)
                meter->fallback += parent.interpreter.get_num_instruction_executed();
            interpreted += num_insts;
        }

        void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception exception) override {
            if (strict())
                std::fprintf(stderr, "ARMSTRICT exception=%d pc=%08x op=%08x\n", int(exception), pc, MemoryReadCode(pc & ~3u).value_or(0));
            switch (exception) {
            case Dynarmic::A32::Exception::UndefinedInstruction: {
                parent.exception_handler(exception_type_undefined_inst, pc);
                break;
            }

            case Dynarmic::A32::Exception::Breakpoint: {
                parent.exception_handler(exception_type_breakpoint, pc);
                return;
            }

            case Dynarmic::A32::Exception::UnpredictableInstruction:
                parent.exception_handler(exception_type_unpredictable, pc);
                return;

            default: {
                parent.exception_handler(exception_type_unk, pc);
                break;
            }
            }
        }

        void CallSVC(std::uint32_t svc) override {
            if (auto *meter = instruction_meter::active) {
                ++meter->svc;
                if (meter->count_svcs) {
                    // The nearest return address into the program's own code.
                    std::uint32_t caller = parent.get_reg(14);
                    const std::uint32_t sp = parent.get_reg(13);
                    for (std::uint32_t i = 0; caller - meter->code_base >= meter->code_size && i < 96; ++i)
                        caller = MemoryRead32(sp + i * 4);
                    if (caller - meter->code_base >= meter->code_size)
                        caller = parent.get_reg(14);
                    ++meter->svcs[std::uint64_t(svc) << 32 | caller];
                }
            }
            parent.system_call_handler(svc);
        }

        void AddTicks(uint64_t ticks) override {
            if (auto *meter = instruction_meter::active)
                meter->slots += ticks;
            parent.ticks_executed += static_cast<std::uint32_t>(ticks - interpreted);
            interpreted = 0;
        }

        std::uint64_t GetTicksRemaining() override {
            return static_cast<std::uint64_t>(common::max<std::int64_t>(static_cast<std::int64_t>(parent.ticks_target)
                    - parent.ticks_executed,
                0));
        }
    };

    std::unique_ptr<Dynarmic::A32::Jit> make_jit(std::unique_ptr<dynarmic_core_callback> &callback, Dynarmic::TLB<9> &tlb_obj,
        decltype(Dynarmic::A32::UserConfig::page_table) pages,
        std::shared_ptr<dynarmic_core_cp15> cp15, Dynarmic::ExclusiveMonitor *monitor, const bool exact_aborts = false) {
        Dynarmic::A32::UserConfig config;
        if (exact_aborts) {
            config.check_halt_on_memory_access = true;
            config.detect_misaligned_access_via_page_table = 32;
            // It would leave out writes of registers that a later instruction replaces.
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        callback->configure_blocks(config);
        config.callbacks = callback.get();
        config.coprocessors[15] = cp15;
        if (pages) {
            config.page_table = pages;
            config.absolute_offset_page_table = true;
        } else {
            config.tlb_entries = tlb_obj.entries.data();
            config.tlb_index_mask_bits = 9;
        }
        config.global_monitor = monitor;
        config.define_unpredictable_behaviour = true;
        config.arch_version = Dynarmic::A32::ArchVersion::v6T2;
        if (callback->strict()) {
            config.page_table = nullptr;
            config.define_unpredictable_behaviour = false;
            config.arch_version = Dynarmic::A32::ArchVersion::v6K;
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }

        return std::make_unique<Dynarmic::A32::Jit>(config);
    }

    dynarmic_core::dynarmic_core(arm::exclusive_monitor *monitor)
        : tlb_obj(12)
        , interpreter(monitor, 12)
        , interpreter_callback_inited(false) {

        std::shared_ptr<dynarmic_core_cp15> cp15 = std::make_shared<dynarmic_core_cp15>();
        cb = std::make_unique<dynarmic_core_callback>(*this, cp15);

        monitor_ = monitor;
        auto monitor_bb = reinterpret_cast<dynarmic_exclusive_monitor *>(monitor);

#if defined(__aarch64__) && defined(__APPLE__)
        pages = std::make_unique<pages_type>();
#endif
        jit = make_jit(cb, tlb_obj, pages.get(), cp15, &monitor_bb->monitor_);
    }

    dynarmic_core::~dynarmic_core() {
        // Embedded counters are owned by the callback.
        jit.reset();
    }

    void dynarmic_core::run(const std::uint32_t instruction_count) {
        ticks_executed = 0;
        ticks_target = instruction_count;

        if (exact_aborts_wanted && !exact_aborts)
            make_exact();
        cb->select_blocks();
        jit->Run();
        deliver_abort();
    }

    void dynarmic_core::want_exact_aborts() {
        // Called while the translated code is running, which has to stop first.
        exact_aborts_wanted = true;
        if (!exact_aborts)
            stop();
    }

    void dynarmic_core::make_exact() {
        exact_aborts = true;
        thread_context context;
        save_context(context);
        auto monitor_bb = reinterpret_cast<dynarmic_exclusive_monitor *>(monitor_);
        jit.reset();
        jit = make_jit(cb, tlb_obj, pages.get(), cb->shared_cp15(), &monitor_bb->monitor_, true);
        load_context(context);
    }

    // The translated code writes the base register back before it accesses the
    // memory, but ARMv6 restores it on an abort. Block transfers of core
    // registers write it back last and need nothing.
    static void undo_writeback(std::array<std::uint32_t, 16> &regs, const std::uint32_t inst, const bool carry) {
        const bool before = inst & (1 << 24), up = inst & (1 << 23), w = inst & (1 << 21);
        std::uint32_t offset = 0;
        bool back = !before || w;

        if ((inst & 0x0C000000) == 0x04000000) {
            offset = inst & 0xFFF;
            if (inst & (1 << 25)) {
                const std::uint32_t value = regs[inst & 15], amount = (inst >> 7) & 31;
                switch ((inst >> 5) & 3) {
                case 0: offset = value << amount; break;
                case 1: offset = amount ? value >> amount : 0; break;
                case 2: offset = static_cast<std::uint32_t>(static_cast<std::int32_t>(value) >> (amount ? amount : 31)); break;
                default: offset = amount ? (value >> amount) | (value << (32 - amount)) : (value >> 1) | (static_cast<std::uint32_t>(carry) << 31); break;
                }
            }
        } else if ((inst & 0x0E000090) == 0x90 && (inst & 0x60)) {
            offset = (inst & (1 << 22)) ? ((inst >> 4) & 0xF0) | (inst & 15) : regs[inst & 15];
        } else if ((inst & 0x0E000000) == 0x0C000000) {
            offset = (inst & 0xFF) * 4;
            back = w;
        } else {
            back = false;
        }
        if (back)
            regs[(inst >> 16) & 15] -= up ? offset : 0u - offset;
    }

    void dynarmic_core::deliver_abort() {
        if (abort.pending) {
            jit->ClearHalt(Dynarmic::HaltReason::MemoryAbort);

            // ARMv6 loads single words from any address.
            std::uint32_t inst = 0;
            const bool thumb = get_cpsr() & 0x20;
            if (!thumb && read_code(get_pc(), &inst))
                undo_writeback(jit->Regs(), inst, get_cpsr() & (1 << 29));
            if (abort.misaligned && (thumb || (inst & 0x0E000000) != 0x08000000)) {
                abort.pending = false;
                cb->InterpreterFallback(get_pc(), 1);
                return;
            }
            abort_handler(this);
        }
    }

    void dynarmic_core::stop() {
        jit->HaltExecution();
    }

    void dynarmic_core::step() {
        cb->select_blocks();
        jit->Step();
        deliver_abort();
    }

    uint32_t dynarmic_core::get_reg(size_t idx) {
        return jit->Regs()[idx];
    }

    uint32_t dynarmic_core::get_sp() {
        return jit->Regs()[13];
    }

    uint32_t dynarmic_core::get_pc() {
        return jit->Regs()[15];
    }

    uint32_t dynarmic_core::get_vfp(size_t idx) {
        return jit->ExtRegs()[idx];
    }

    void dynarmic_core::set_reg(size_t idx, uint32_t val) {
        jit->Regs()[idx] = val;
    }

    void dynarmic_core::set_pc(uint32_t val) {
        jit->Regs()[15] = val;
    }

    void dynarmic_core::set_sp(uint32_t val) {
        jit->Regs()[13] = val;
    }

    void dynarmic_core::set_lr(uint32_t val) {
        jit->Regs()[14] = val;
    }

    void dynarmic_core::set_vfp(size_t idx, uint32_t val) {
        jit->ExtRegs()[idx] = val;
    }

    uint32_t dynarmic_core::get_lr() {
        return jit->Regs()[14];
    }

    uint32_t dynarmic_core::get_cpsr() {
        return jit->Cpsr();
    }

    uint32_t dynarmic_core::get_fpscr() {
        return jit->Fpscr();
    }

    void dynarmic_core::set_cpsr(uint32_t val) {
        jit->SetCpsr(val);
    }

    void dynarmic_core::set_fpscr(uint32_t val) {
        jit->SetFpscr(val);
    }

    void dynarmic_core::save_context(thread_context &ctx) {
        ctx.cpsr = get_cpsr();
        ctx.fpscr = get_fpscr();

        for (uint8_t i = 0; i < 16; i++) {
            ctx.cpu_registers[i] = get_reg(i);
        }

        for (uint8_t i = 0; i < 64; i++) {
            ctx.fpu_registers[i] = get_vfp(i);
        }

        ctx.uprw = cb->get_cp15()->get_uprw();
    }

    void dynarmic_core::load_context(const thread_context &ctx) {
        // A new thread must not inherit the previous thread's LDREX reservation.
        jit->ClearExclusiveState();

        for (uint8_t i = 0; i < 16; i++) {
            jit->Regs()[i] = ctx.cpu_registers[i];
        }

        for (uint8_t i = 0; i < 64; i++) {
            jit->ExtRegs()[i] = ctx.fpu_registers[i];
        }

        set_cpsr(ctx.cpsr);
        set_fpscr(ctx.fpscr);

        cb->get_cp15()->set_uprw(ctx.uprw);
    }

    bool dynarmic_core::is_thumb_mode() {
        return get_cpsr() & 0x20;
    }

    void dynarmic_core::set_tlb_page(address vaddr, std::uint8_t *ptr, prot protection) {
        if (pages) {
            auto &entry = (*pages)[vaddr >> 12];
            if (protection != prot_read_write && protection != prot_read_write_exec) {
                entry = nullptr;
                return;
            }
            if (!entry) {
                // Repeated dirty/re-map cycles can enqueue the same page.
                if (active_pages.size() >= pages->size()) {
                    flush_tlb();
                }
                active_pages.push_back(vaddr >> 12);
            }
            entry = reinterpret_cast<std::uint8_t *>(reinterpret_cast<std::uintptr_t>(ptr) - vaddr);
            return;
        }
        Dynarmic::MemoryPermission prot_flags = Dynarmic::MemoryPermission::Read;
        switch (protection) {
        case prot_read:
            prot_flags |= Dynarmic::MemoryPermission::Read;
            break;

        case prot_read_write:
            prot_flags |= Dynarmic::MemoryPermission::ReadWrite;
            break;

        case prot_read_exec:
            prot_flags |= (Dynarmic::MemoryPermission::Read | Dynarmic::MemoryPermission::Execute);
            break;

        case prot_read_write_exec:
            prot_flags |= (Dynarmic::MemoryPermission::Read | Dynarmic::MemoryPermission::Write | Dynarmic::MemoryPermission::Execute);
            break;

        default:
            break;
        }

        tlb_obj.Add(vaddr, ptr, prot_flags);
    }

    void dynarmic_core::dirty_tlb_page(address addr) {
        if (pages) {
            (*pages)[addr >> 12] = nullptr;
            return;
        }
        tlb_obj.MakeDirty(addr);
    }

    void dynarmic_core::flush_tlb() {
        if (pages) {
            for (auto page : active_pages) {
                (*pages)[page] = nullptr;
            }
            active_pages.clear();
            return;
        }
        tlb_obj.Flush();
    }

    void dynarmic_core::clear_instruction_cache() {
        jit->ClearCache();
    }

    void dynarmic_core::imb_range(address addr, std::size_t size) {
        jit->InvalidateCacheRange(addr, size);
    }

    std::uint32_t dynarmic_core::get_num_instruction_executed() {
        return ticks_executed;
    }

    dynarmic_exclusive_monitor::dynarmic_exclusive_monitor(const std::size_t processor_count)
        : monitor_(processor_count) {
    }

    std::uint8_t dynarmic_exclusive_monitor::exclusive_read8(core *cc, address vaddr) {
        return monitor_.ReadAndMark<std::uint8_t>(cc->core_number(), vaddr, [&]() -> std::uint8_t {
            // TODO: Access violation if there is
            std::uint8_t val = 0;
            read_8bit(cc, vaddr, &val);

            return val;
        });
    }

    std::uint16_t dynarmic_exclusive_monitor::exclusive_read16(core *cc, address vaddr) {
        return monitor_.ReadAndMark<std::uint16_t>(cc->core_number(), vaddr, [&]() -> std::uint16_t {
            // TODO: Access violation if there is
            std::uint16_t val = 0;
            read_16bit(cc, vaddr, &val);

            return val;
        });
    }

    std::uint32_t dynarmic_exclusive_monitor::exclusive_read32(core *cc, address vaddr) {
        return monitor_.ReadAndMark<std::uint32_t>(cc->core_number(), vaddr, [&]() -> std::uint32_t {
            // TODO: Access violation if there is
            std::uint32_t val = 0;
            read_32bit(cc, vaddr, &val);

            return val;
        });
    }

    std::uint64_t dynarmic_exclusive_monitor::exclusive_read64(core *cc, address vaddr) {
        return monitor_.ReadAndMark<std::uint64_t>(cc->core_number(), vaddr, [&]() -> std::uint64_t {
            // TODO: Access violation if there is
            std::uint64_t val = 0;
            read_64bit(cc, vaddr, &val);

            return val;
        });
    }

    void dynarmic_exclusive_monitor::clear_exclusive() {
        monitor_.Clear();
    }

    bool dynarmic_exclusive_monitor::exclusive_write8(core *cc, address vaddr, std::uint8_t value) {
        return monitor_.DoExclusiveOperation<std::uint8_t>(cc->core_number(), vaddr, [&](std::uint8_t expected) -> bool {
            const std::int32_t res = write_8bit(cc, vaddr, value, expected);

            // TODO: Parse access violation errors
            return res > 0;
        });
    }

    bool dynarmic_exclusive_monitor::exclusive_write16(core *cc, address vaddr, std::uint16_t value) {
        return monitor_.DoExclusiveOperation<std::uint16_t>(cc->core_number(), vaddr, [&](std::uint16_t expected) -> bool {
            const std::int32_t res = write_16bit(cc, vaddr, value, expected);

            // TODO: Parse access violation errors
            return res > 0;
        });
    }

    bool dynarmic_exclusive_monitor::exclusive_write32(core *cc, address vaddr, std::uint32_t value) {
        return monitor_.DoExclusiveOperation<std::uint32_t>(cc->core_number(), vaddr, [&](std::uint32_t expected) -> bool {
            const std::int32_t res = write_32bit(cc, vaddr, value, expected);

            // TODO: Parse access violation errors
            return res > 0;
        });
    }

    bool dynarmic_exclusive_monitor::exclusive_write64(core *cc, address vaddr, std::uint64_t value) {
        return monitor_.DoExclusiveOperation<std::uint64_t>(cc->core_number(), vaddr, [&](std::uint64_t expected) -> bool {
            const std::int32_t res = write_64bit(cc, vaddr, value, expected);

            // TODO: Parse access violation errors
            return res > 0;
        });
    }
}
