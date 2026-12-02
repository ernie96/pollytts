#include "write_c.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>

namespace aotgen {

namespace {

namespace fs = std::filesystem;

std::string hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(v));
    return b;
}

class GroupWriter {
public:
    GroupWriter(const std::string& prefix, const LibOutput& lib, const std::set<BlockKey>& present)
        : prefix_(prefix), lib_(lib), present_(present) {}

    std::string box(const BlockKey& k) const { return "K_" + prefix_ + "_" + hex(k.offset) + "_" + hex(k.upper); }

    // One C function for the blocks of a group; records referenced boxes in refs.
    std::string function(size_t gi, const std::vector<size_t>& members, std::set<BlockKey>& refs) {
        local_.clear();
        for (size_t i = 0; i < members.size(); ++i) local_[lib_.blocks[members[i]].key] = i;
        uses_ind_ = false;
        uses_call_ = false;
        call_returns_.clear();
        inlined_written_ = 0;
        inlined_ext_written_ = 0;
        uint32_t written = 1u << 15, ext_written = 0;
        for (size_t m : members) {
            written |= lib_.blocks[m].regs_written;
            ext_written |= lib_.blocks[m].ext_written;
        }

        std::string body;
        for (size_t i = 0; i < members.size(); ++i) {
            const TranslatedBlock& tb = lib_.blocks[members[i]];
            body += "L" + std::to_string(i) + ": {\n" + resolve(tb, refs) + "}\n";
        }
        written |= inlined_written_;
        ext_written |= inlined_ext_written_;
        if (uses_ind_) {
            // Indirect branches (jump tables, returns into this function) land here.
            std::map<uint32_t, std::vector<std::pair<uint32_t, size_t>>> by_off;
            for (const auto& [k, i] : local_) by_off[k.offset].push_back({k.upper, i});
            body += "Lind:\n    switch (r15 - B) {\n";
            for (const auto& [off, v] : by_off) {
                body += "    case 0x" + hex(off) + "u:";
                for (const auto& [up, i] : v) body += " if (c->upper == 0x" + hex(up) + "u) goto L" + std::to_string(i) + ";";
                body += " break;\n";
            }
            body += "    default: break;\n    }\n    AOT_EXIT(0);\n";
        }

        std::string sync, reload;
        for (int r = 0; r < 16; ++r) {
            const std::string n = std::to_string(r);
            if (written & (1u << r)) sync += " c->r[" + n + "] = r" + n + ";";
            reload += " r" + n + " = c->r[" + n + "];";
        }
        for (int d = 0; d < 32; ++d) {
            const std::string n = std::to_string(d);
            if (ext_written & (1u << d)) sync += " SETD(c, " + n + ", d" + n + ");";
            reload += " d" + n + " = GETD(c, " + n + ");";
        }
        std::string f = "static const AotBox* " + gname(gi) + "(AotCtx* c, uint32_t B, uint32_t entry) {\n";
        f += "    uint8_t* const M = c->mem;\n    uint32_t";
        for (int r = 0; r < 16; ++r) {
            f += " r" + std::to_string(r) + " = c->r[" + std::to_string(r) + "]" + (r < 15 ? "," : ";\n");
        }
        f += "    uint64_t";
        for (int d = 0; d < 32; ++d) {
            f += " d" + std::to_string(d) + " = GETD(c, " + std::to_string(d) + ")" + (d < 31 ? "," : ";\n");
        }
        f += "    uint32_t nzcv = c->nzcv;\n    uint64_t ic = 0;\n    (void)M;\n";
        f += "    const AotBox* exit_box = 0;\n";
        if (uses_call_) f += "    const AotBox* call_box = 0;\n    uint32_t call_ro = 0, call_ru = 0, call_k = 0;\n";
        f += "#define AOT_SYNC" + sync + " c->nzcv = nzcv;\n";
        f += "#define AOT_RELOAD" + reload + " nzcv = c->nzcv;\n";
        // Every exit and call shares one copy of the register write-back.
        f += "#define AOT_EXIT(x) do { exit_box = (x); goto Lexit; } while (0)\n";
        f += "    switch (entry) {\n";
        for (size_t i = 0; i < members.size(); ++i) {
            f += "    case " + std::to_string(i) + "u: goto L" + std::to_string(i) + ";\n";
        }
        f += "    default: AOT_EXIT(0);\n    }\n";
        f += body;
        if (uses_call_) {
            // The call came back where it should: continue at the return block of the call site
            // (call_k) directly, without searching the function's blocks for the address.
            f += "Lcall:\n    AOT_SYNC c->insns += ic; ic = 0;\n    aot_call(c, call_box, B, B + call_ro, call_ru);\n"
                 "    AOT_RELOAD\n    if (r15 != B + call_ro || c->upper != call_ru || c->halt) return 0;\n"
                 "    switch (call_k) {\n";
            for (size_t k = 0; k < call_returns_.size(); ++k) {
                f += "    case " + std::to_string(k) + "u: goto L" + std::to_string(call_returns_[k]) + ";\n";
            }
            f += "    default: goto Lind;\n    }\n";
        }
        f += "Lexit:\n    AOT_SYNC c->insns += ic;\n    return exit_box;\n";
        f += "#undef AOT_SYNC\n#undef AOT_RELOAD\n#undef AOT_EXIT\n}\n";
        bool exclusive = false;
        for (size_t m : members) exclusive |= lib_.blocks[m].uses_exclusive;
        for (size_t i = 0; i < members.size(); ++i) {
            const TranslatedBlock& tb = lib_.blocks[members[i]];
            f += "const AotBox " + box(tb.key) + " = {" + gname(gi) + ", " + std::to_string(i) + "u, " +
                 std::to_string(tb.guest_insns) + "u, " + std::to_string(tb.cond_fail_insns) + "u, " +
                 (exclusive ? "AOT_BOX_EXCLUSIVE" : "0u") + "};\n";
        }
        return f;
    }

private:
    std::string gname(size_t gi) const { return "G_" + prefix_ + "_" + std::to_string(gi); }

    static std::string set_pc(const BlockKey& k) {
        return "r15 = B + 0x" + hex(k.offset) + "u; c->upper = 0x" + hex(k.upper) + "u; ";
    }

    std::string exit_to(const BlockKey& k, std::set<BlockKey>& refs) {
        if (!present_.count(k)) return "{ " + set_pc(k) + "AOT_EXIT(0); }";
        refs.insert(k);
        return "{ " + set_pc(k) + "AOT_EXIT(&" + box(k) + "); }";
    }

    // While block K runs, c->upper equals K's upper (blocks are entered only with it), so a goto
    // to a block with the same upper needs no store unless this block may have changed it. r15 is
    // only needed when leaving the function.
    std::string link(const TranslatedBlock& from, const BlockKey& k, std::set<BlockKey>& refs) {
        auto it = local_.find(k);
        if (it == local_.end()) return exit_to(k, refs);
        std::string g = "goto L" + std::to_string(it->second) + ";";
        if (k.upper != from.key.upper || from.modifies_upper) g = "c->upper = 0x" + hex(k.upper) + "u; " + g;
        if (k.offset > from.key.offset) return "{ " + g + " }";
        // Backward branch: let a stop request interrupt loops.
        refs.insert(k);
        return "{ if (c->halt) { " + set_pc(k) + "AOT_EXIT(&" + box(k) + "); } " + g + " }";
    }

    // A call goes through the function's shared Lcall, which continues at the call site's return
    // block (call_k) when it is in this function and the callee came back there.
    std::string call(const BlockKey& t, const std::string& target, const BlockKey& ret, std::set<BlockKey>&) {
        uses_call_ = true;
        uses_ind_ = true;
        return "{ " + set_pc(t) + "call_box = " + target + "; call_ro = 0x" + hex(ret.offset) + "u; call_ru = 0x" +
               hex(ret.upper) + "u;" + call_site(ret) + " goto Lcall; }";
    }
    std::string icall(const BlockKey& ret) {
        uses_call_ = true;
        uses_ind_ = true;
        return "{ call_box = 0; call_ro = 0x" + hex(ret.offset) + "u; call_ru = 0x" + hex(ret.upper) + "u;" +
               call_site(ret) + " goto Lcall; }";
    }
    // Numbers the call sites whose return block is in this function (call_k); others use Lind.
    std::string call_site(const BlockKey& ret) {
        auto it = local_.find(ret);
        if (it == local_.end()) return " call_k = 0xFFFFFFFFu;";
        call_returns_.push_back(it->second);
        return " call_k = " + std::to_string(call_returns_.size() - 1) + "u;";
    }

    // A call to a block that only computes an address and jumps there (a PLT entry, a veneer):
    // such a block is copied into the call site, so the call goes straight to the final target
    // instead of through the stub's own C function first.
    const TranslatedBlock* jump_stub(const BlockKey& k) const {
        auto it = std::lower_bound(lib_.blocks.begin(), lib_.blocks.end(), k,
                                   [](const TranslatedBlock& b, const BlockKey& key) { return b.key < key; });
        if (it == lib_.blocks.end() || !(it->key == k)) return nullptr;
        const std::string& code = it->c_code;
        if (it->guest_insns > 4 || it->uses_exclusive) return nullptr;
        const size_t ind = code.find("AOT_IND;");
        if (ind == std::string::npos || code.find("AOT_IND;", ind + 1) != std::string::npos) return nullptr;
        for (const char* other : {"AOT_LINK", "AOT_CALL", "AOT_ICALL", "AOT_EXIT", "AOT_SYNC", "c->svc", "c->exception"}) {
            if (code.find(other) != std::string::npos) return nullptr;
        }
        return &*it;
    }
    std::string inline_stub(const BlockKey& t, const TranslatedBlock& stub, const BlockKey& ret) {
        inlined_written_ |= stub.regs_written;
        inlined_ext_written_ |= stub.ext_written;
        std::string code = stub.c_code;
        code.replace(code.find("AOT_IND;"), 8, icall(ret));
        // The stub runs with its own entry state (c->upper) as if it had been branched to.
        return "{ c->upper = 0x" + hex(t.upper) + "u;\n" + code + "}";
    }

    // Replaces the markers emit_c.cpp leaves in a block body.
    std::string resolve(const TranslatedBlock& tb, std::set<BlockKey>& refs) {
        const std::string& code = tb.c_code;
        std::string out;
        size_t pos = 0;
        while (true) {
            const size_t p = code.find("AOT_", pos);
            if (p == std::string::npos) break;
            unsigned a = 0, b = 0, c = 0, d = 0;
            std::string repl;
            size_t len = 0;
            if (code.compare(p, 9, "AOT_LINK(") == 0 &&
                std::sscanf(code.c_str() + p, "AOT_LINK(0x%xu,0x%xu);", &a, &b) == 2) {
                repl = link(tb, {a, b}, refs);
            } else if (code.compare(p, 9, "AOT_CALL(") == 0 &&
                       std::sscanf(code.c_str() + p, "AOT_CALL(0x%xu,0x%xu,0x%xu,0x%xu);", &a, &b, &c, &d) == 4) {
                const BlockKey t{a, b};
                std::string target = "0";
                if (present_.count(t)) {
                    refs.insert(t);
                    target = "&" + box(t);
                }
                if (const TranslatedBlock* stub = jump_stub(t)) {
                    repl = inline_stub(t, *stub, {c, d});
                } else {
                    repl = call(t, target, {c, d}, refs);
                }
            } else if (code.compare(p, 10, "AOT_ICALL(") == 0 &&
                       std::sscanf(code.c_str() + p, "AOT_ICALL(0x%xu,0x%xu);", &c, &d) == 2) {
                repl = icall({c, d});
            } else if (code.compare(p, 8, "AOT_IND;") == 0) {
                uses_ind_ = true;
                repl = "goto Lind;";
                len = 8;
            } else {
                out.append(code, pos, p + 4 - pos);
                pos = p + 4;
                continue;
            }
            if (!len) len = code.find(';', p) + 1 - p;
            out.append(code, pos, p - pos);
            out += repl;
            pos = p + len;
        }
        out.append(code, pos, std::string::npos);
        return out;
    }

    std::string prefix_;
    const LibOutput& lib_;
    const std::set<BlockKey>& present_;
    std::map<BlockKey, size_t> local_;
    bool uses_ind_ = false;
    bool uses_call_ = false;
    std::vector<size_t> call_returns_;  // call_k -> local block index of the return address
    uint32_t inlined_written_ = 0;      // registers written by inlined jump stubs
    uint32_t inlined_ext_written_ = 0;
};

}  // namespace

void write_module(const fs::path& out, const std::string& name, const std::vector<LibOutput>& libs,
                  size_t blocks_per_file) {
    std::string index_decls, lib_rows;
    size_t lib_count = 0;
    for (size_t li = 0; li < libs.size(); ++li) {
        const LibOutput& lib = libs[li];
        if (lib.blocks.empty()) continue;
        const std::string prefix = name + "_" + std::to_string(li);
        std::set<BlockKey> present;
        for (const auto& tb : lib.blocks) present.insert(tb.key);
        GroupWriter gw(prefix, lib, present);

        size_t part = 0, gi = 0;
        while (gi < lib.groups.size()) {
            std::string fns;
            std::set<BlockKey> refs, defined;
            size_t n = 0;
            for (; gi < lib.groups.size() && (n == 0 || n + lib.groups[gi].size() <= blocks_per_file); ++gi) {
                fns += gw.function(gi, lib.groups[gi], refs);
                for (size_t m : lib.groups[gi]) defined.insert(lib.blocks[m].key);
                n += lib.groups[gi].size();
            }
            std::string src = "/* Generated by aotgen from " + lib.guest_path + ". Do not edit. */\n#include \"aot_rt.h\"\n";
            for (const auto& k : defined) src += "extern const AotBox " + gw.box(k) + ";\n";
            for (const auto& k : refs) {
                if (!defined.count(k)) src += "extern const AotBox " + gw.box(k) + ";\n";
            }
            src += fns;
            std::ofstream o(out / (prefix + "_" + std::to_string(part++) + ".c"), std::ios::binary);
            o << src;
        }

        std::string entries = "static const AotEntry E_" + prefix + "[] = {\n";
        for (const auto& tb : lib.blocks) {
            index_decls += "extern const AotBox " + gw.box(tb.key) + ";\n";
            entries += "    {0x" + hex(tb.key.offset) + "u, 0x" + hex(tb.key.upper) + "u, &" + gw.box(tb.key) + "},\n";
        }
        index_decls += entries + "};\n";
        std::string path_lit;
        for (char ch : lib.guest_path) {
            if (ch == '\\' || ch == '"') path_lit += '\\';
            path_lit += ch;
        }
        lib_rows += "    {\"" + path_lit + "\", 0x" + hex(lib.hash_offset) + "u, 0x" + hex(lib.hash_length) + "u, 0x" +
                    hex(lib.hash) + "ull, " + std::to_string(lib.blocks.size()) + "u, E_" + prefix + "},\n";
        ++lib_count;
    }
    std::string idx = "/* Generated by aotgen. Do not edit. */\n#include \"aot_rt.h\"\n" + index_decls;
    idx += "static const AotLib L_" + name + "[] = {\n" + lib_rows + "};\n";
    idx += "const AotModule aot_module_" + name + " = {\"" + name + "\", " + std::to_string(lib_count) + "u, L_" + name +
           "};\n";
    std::ofstream o(out / (name + "_index.c"), std::ios::binary);
    o << idx;
}

}  // namespace aotgen
