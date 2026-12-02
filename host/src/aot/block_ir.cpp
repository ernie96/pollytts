#include "block_ir.h"

#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <exception>
#include <optional>
#include <unordered_map>

#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/frontend/A32/translate/translate_callbacks.h"
#include "dynarmic/interface/A32/config.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/ir/value.h"

namespace aotgen {

using namespace Dynarmic;

namespace {

class CodeReader final : public A32::TranslateCallbacks {
public:
    CodeReader(const std::vector<uint8_t>& data, uint32_t base) : data_(data), base_(base) {}
    std::optional<std::uint32_t> MemoryReadCode(A32::VAddr vaddr) override {
        const uint64_t off = uint32_t(vaddr - base_);
        if (off + 4 > data_.size()) return std::nullopt;
        uint32_t v;
        std::memcpy(&v, data_.data() + off, 4);
        return v;
    }
    bool PreCodeReadHook(bool, A32::VAddr, A32::IREmitter&) override { return true; }
    void PreCodeTranslationHook(bool, A32::VAddr, A32::IREmitter&) override {}
    std::uint64_t GetTicksForCode(bool, A32::VAddr, std::uint32_t) override { return 1; }

private:
    const std::vector<uint8_t>& data_;
    uint32_t base_;
};

// Supplies read-only memory to A32ConstantMemoryReads: the library's executable segments, which the
// guest never writes (libraries with text relocations are not translated) and which the runtime
// checks by hash before using the translation.
class ConstMemory final : public A32::UserCallbacks {
public:
    ConstMemory(const std::vector<uint8_t>& data, const ElfScan& elf, uint32_t base, BlockIR* out)
        : data_(data), elf_(elf), base_(base), out_(out) {}
    bool IsReadOnlyMemory(A32::VAddr vaddr) override {
        const uint32_t off = vaddr - base_;
        return off <= data_.size() - 8 && elf_.in_exec(off) && elf_.in_exec(off + 7);
    }
    std::uint8_t MemoryRead8(A32::VAddr a) override { return read<std::uint8_t>(a); }
    std::uint16_t MemoryRead16(A32::VAddr a) override { return read<std::uint16_t>(a); }
    std::uint32_t MemoryRead32(A32::VAddr a) override { return read<std::uint32_t>(a); }
    std::uint64_t MemoryRead64(A32::VAddr a) override { return read<std::uint64_t>(a); }
    void MemoryWrite8(A32::VAddr, std::uint8_t) override {}
    void MemoryWrite16(A32::VAddr, std::uint16_t) override {}
    void MemoryWrite32(A32::VAddr, std::uint32_t) override {}
    void MemoryWrite64(A32::VAddr, std::uint64_t) override {}
    void InterpreterFallback(A32::VAddr, size_t) override {}
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(A32::VAddr, A32::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 0; }

private:
    template <typename T>
    T read(A32::VAddr vaddr) {
        const uint32_t off = vaddr - base_;
        T v{};
        std::memcpy(&v, data_.data() + off, sizeof(T));
        if (out_) {
            out_->folded_lo = std::min(out_->folded_lo, off);
            out_->folded_hi = std::max<uint32_t>(out_->folded_hi, off + sizeof(T));
            out_->folded_words.push_back(off & ~3u);
            if constexpr (sizeof(T) == 8) out_->folded_words.push_back((off & ~3u) + 4);
        }
        return v;
    }
    const std::vector<uint8_t>& data_;
    const ElfScan& elf_;
    uint32_t base_;
    BlockIR* out_;
};

// Dynarmic asserts on some encodings it never expects to see (data decoded as code). Discovery
// can reach such bytes through a wrong ARM/Thumb guess, so an assertion only rejects the block.
std::jmp_buf g_guard;
bool g_guarded = false;

[[noreturn]] void on_terminate() {
    if (g_guarded) std::longjmp(g_guard, 1);
    std::abort();
}
void on_abort(int) {
    if (g_guarded) std::longjmp(g_guard, 1);
}

// Same frontend options and IR passes as Dynarmic's A32 x64 backend with our configuration
// (ARMv7, define_unpredictable_behaviour, hints not hooked, all safe optimizations).
Dynarmic::IR::Block* translate_raw(const std::vector<uint8_t>& data, const ElfScan& elf, uint32_t base,
                                   const BlockKey& key, BlockIR* out) {
    CodeReader reader(data, base);
    ConstMemory memory(data, elf, base, out);
    const uint64_t loc = (uint64_t(key.upper) << 32) | uint32_t(base + key.offset);
    A32::TranslationOptions topt{A32::ArchVersion::v7, true, false};
    auto* block = new IR::Block(A32::Translate(A32::LocationDescriptor{IR::LocationDescriptor{loc}}, &reader, topt));
    Optimization::PolyfillPass(*block, {.sha256 = true, .vector_multiply_widen = true});
    Optimization::NamingPass(*block);
    Optimization::A32GetSetElimination(*block, {.convert_nz_to_nzc = true});
    Optimization::DeadCodeElimination(*block);
    Optimization::A32ConstantMemoryReads(*block, &memory);
    Optimization::ConstantPropagation(*block);
    Optimization::DeadCodeElimination(*block);
    Optimization::IdentityRemovalPass(*block);
    Optimization::VerificationPass(*block);
    return block;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4611)
#endif
Dynarmic::IR::Block* translate_guarded(const std::vector<uint8_t>& data, const ElfScan& elf, uint32_t base,
                                       const BlockKey& key, BlockIR* out) {
    static bool installed = false;
    if (!installed) {
        std::set_terminate(on_terminate);
        std::signal(SIGABRT, on_abort);
        installed = true;
    }
    Dynarmic::IR::Block* volatile result = nullptr;
    g_guarded = true;
    // No objects with destructors live in this frame; a longjmp here only leaks the rejected block.
    if (setjmp(g_guard) == 0) result = translate_raw(data, elf, base, key, out);
    g_guarded = false;
    return result;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

bool same_loc(const IR::LocationDescriptor& a, const IR::LocationDescriptor& b) {
    return (a.Value() >> 32) == (b.Value() >> 32) && uint32_t(uint32_t(b.Value()) - uint32_t(a.Value())) == kDelta;
}

bool same_terminal(const IR::Terminal& a, const IR::Terminal& b, std::string& err) {
    if (a.which() != b.which()) {
        err = "terminal kind differs";
        return false;
    }
    using namespace IR::Term;
    if (auto* x = boost::get<LinkBlock>(&a)) return same_loc(x->next, boost::get<LinkBlock>(b).next) || (err = "link", false);
    if (auto* x = boost::get<LinkBlockFast>(&a)) return same_loc(x->next, boost::get<LinkBlockFast>(b).next) || (err = "linkfast", false);
    if (auto* x = boost::get<Interpret>(&a)) return same_loc(x->next, boost::get<Interpret>(b).next) || (err = "interp", false);
    if (auto* x = boost::get<If>(&a)) {
        const auto& y = boost::get<If>(b);
        return x->if_ == y.if_ && same_terminal(x->then_, y.then_, err) && same_terminal(x->else_, y.else_, err);
    }
    if (auto* x = boost::get<CheckBit>(&a)) {
        const auto& y = boost::get<CheckBit>(b);
        return same_terminal(x->then_, y.then_, err) && same_terminal(x->else_, y.else_, err);
    }
    if (auto* x = boost::get<CheckHalt>(&a)) return same_terminal(x->else_, boost::get<CheckHalt>(b).else_, err);
    return true;
}

// Compares the two translations and marks immediates that moved with the base as relative.
bool find_relocs(IR::Block& b1, IR::Block& b2, RelocMask& mask, std::vector<uint32_t>& values, std::string& err) {
    if (b1.size() != b2.size()) {
        err = "instruction count differs";
        return false;
    }
    std::unordered_map<const IR::Inst*, size_t> idx1, idx2;
    size_t n = 0;
    for (auto& i : b1) idx1[&i] = n++;
    n = 0;
    for (auto& i : b2) idx2[&i] = n++;
    mask.assign(b1.size(), 0);
    auto it2 = b2.begin();
    size_t pos = 0;
    for (auto it1 = b1.begin(); it1 != b1.end(); ++it1, ++it2, ++pos) {
        if (it1->GetOpcode() != it2->GetOpcode() || it1->NumArgs() != it2->NumArgs()) {
            err = "opcode differs";
            return false;
        }
        for (size_t a = 0; a < it1->NumArgs(); ++a) {
            const IR::Value v1 = it1->GetArg(a), v2 = it2->GetArg(a);
            if (v1.IsImmediate() != v2.IsImmediate()) {
                err = "argument kind differs";
                return false;
            }
            if (!v1.IsImmediate()) {
                if (idx1[v1.GetInst()] != idx2[v2.GetInst()]) {
                    err = "argument wiring differs";
                    return false;
                }
                continue;
            }
            const IR::Type t = v1.GetType();
            if (t != IR::Type::U1 && t != IR::Type::U8 && t != IR::Type::U16 && t != IR::Type::U32 &&
                t != IR::Type::U64) {
                continue;
            }
            const uint64_t x = v1.GetImmediateAsU64(), y = v2.GetImmediateAsU64();
            if (x == y) continue;
            // Location descriptors: fastmem bookkeeping (unused) and PushRSB (a return address,
            // read from the first translation).
            const bool is_loc_arg = a == 0 && t == IR::Type::U64 &&
                                    (it1->IsMemoryReadOrWrite() || it1->GetOpcode() == IR::Opcode::PushRSB);
            if (is_loc_arg) continue;
            if (t == IR::Type::U32 && uint32_t(y - x) == kDelta) {
                mask[pos] |= 1u << a;
                const bool is_address = a == 1 && it1->IsMemoryReadOrWrite();
                if (!is_address && it1->GetOpcode() != IR::Opcode::A32BXWritePC &&
                    it1->GetOpcode() != IR::Opcode::A32ExceptionRaised) {
                    values.push_back(static_cast<uint32_t>(x) - kBase1);
                }
                continue;
            }
            err = "immediate depends on the PC in an unsupported way (" + IR::GetNameOf(it1->GetOpcode()) +
                  " arg " + std::to_string(a) + ")";
            return false;
        }
    }
    if (b1.GetCondition() != b2.GetCondition()) {
        err = "condition differs";
        return false;
    }
    if (b1.HasConditionFailedLocation() &&
        !same_loc(b1.ConditionFailedLocation(), b2.ConditionFailedLocation())) {
        err = "condition-failed location differs";
        return false;
    }
    return same_terminal(b1.GetTerminal(), b2.GetTerminal(), err);
}

}  // namespace

std::unique_ptr<BlockIR> translate_block(const std::vector<uint8_t>& data, const ElfScan& elf, const BlockKey& key,
                                         std::string& err) {
    auto out = std::make_unique<BlockIR>();
    std::unique_ptr<IR::Block> b1(translate_guarded(data, elf, kBase1, key, out.get()));
    if (!b1) {
        err = "rejected by the Dynarmic frontend";
        return nullptr;
    }
    std::unique_ptr<IR::Block> b2(translate_guarded(data, elf, kBase2, key, nullptr));
    if (!b2) {
        err = "rejected by the Dynarmic frontend";
        return nullptr;
    }
    if (!find_relocs(*b1, *b2, out->relocs, out->address_values, err)) return nullptr;
    out->block = std::move(b1);
    return out;
}

void collect_links(const IR::Terminal& t, std::vector<IR::LocationDescriptor>& out) {
    using namespace IR::Term;
    if (auto* x = boost::get<LinkBlock>(&t)) out.push_back(x->next);
    if (auto* x = boost::get<LinkBlockFast>(&t)) out.push_back(x->next);
    if (auto* x = boost::get<If>(&t)) {
        collect_links(x->then_, out);
        collect_links(x->else_, out);
    }
    if (auto* x = boost::get<CheckBit>(&t)) {
        collect_links(x->then_, out);
        collect_links(x->else_, out);
    }
    if (auto* x = boost::get<CheckHalt>(&t)) collect_links(x->else_, out);
}

}  // namespace aotgen
