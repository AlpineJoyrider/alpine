// The machine outliner (Os and Oz): instruction sequences that repeat across a module move into
// a shared function, and each copy becomes a call to it.
//
// It runs on finished machine code, after frame lowering, so that prologues and epilogues take
// part. Two kinds of sequence qualify:
// - Called: `call outlined` replaces the sequence, and the outlined function ends with `ret`.
//   The call moves rsp by 8, so the sequence must not touch rsp (no push, pop, call or rsp
//   operand). Everything else, including rbp-relative frame accesses, works unchanged.
// - Tail: a sequence that ends its block with `ret` becomes `jmp outlined`. The jump leaves the
//   stack as it was, so these may push, pop, call and use rsp: shared epilogues are the
//   common case.
// Branches to blocks never move. Each sequence is compared by its encoding, so identical
// bytes (and relocations) mean identical behavior.

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/encoder.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;

enum class placement : u8 { anywhere, tail_only, never };

bool touches_rsp(const mir::instr& i) {
    for (const operand& o : i.ops) {
        if (o.kind == operand_kind::reg_ref && o.r == rsp) {
            return true;
        }
        if (o.kind == operand_kind::mem && (o.mem.base == rsp || o.mem.index == rsp)) {
            return true;
        }
    }
    auto has = [](const std::vector<mir::reg>& regs) {
        return std::ranges::find(regs, rsp) != regs.end();
    };
    return has(i.implicit_uses) || has(i.implicit_defs);
}

placement classify(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    switch (o) {
    case op::jmp:
    case op::jcc:
    case op::ud2:
        return placement::never;
    case op::push:
    case op::pop:
    case op::call:
    case op::ret:
        return placement::tail_only;
    default:
        return touches_rsp(i) ? placement::tail_only : placement::anywhere;
    }
}

/// One instruction of the module, in order.
struct site {
    mir::function* fn;
    u32 block;
    u32 index;
    u32 id;   ///< Equal ids: equal encodings. 0 for instructions that never move.
    u32 size; ///< Encoded bytes.
    placement where;
    bool block_end; ///< The last instruction of its block.
};

struct candidate {
    u32 length;
    bool tail;
    std::vector<usize> starts; ///< Indices into the site list.
    i64 savings;
};

constexpr u32 max_length = 32;
constexpr u32 call_size = 5; ///< call rel32 or jmp rel32.

i64 savings_of(u32 bytes, usize count, bool tail) {
    i64 each = static_cast<i64>(bytes) - call_size;
    return each * static_cast<i64>(count) - (static_cast<i64>(bytes) + (tail ? 0 : 1));
}

} // namespace

usize outline_machine_code(mir::module& m) {
    std::vector<site> sites;
    std::map<std::string, u32> ids;
    std::vector<usize> block_starts; // site index where each block starts
    for (auto& f : m.functions) {
        for (u32 b = 0; b < f->blocks().size(); ++b) {
            const auto& code = f->blocks()[b].instrs;
            for (u32 k = 0; k < code.size(); ++k) {
                const mir::instr& i = code[k];
                site s{f.get(), b, k, 0, 0, classify(i), k + 1 == code.size()};
                if (s.where != placement::never) {
                    auto encoded = encode(i);
                    if (!encoded) {
                        s.where = placement::never;
                    } else {
                        std::string key(encoded->code.begin(), encoded->code.end());
                        for (const obj::relocation& r : encoded->relocs) {
                            key += '|' + std::to_string(r.offset) + ',' + std::to_string(r.symbol) +
                                   ',' + std::to_string(static_cast<int>(r.kind)) + ',' +
                                   std::to_string(r.addend);
                        }
                        auto [it, added] = ids.try_emplace(key, static_cast<u32>(ids.size() + 1));
                        s.id = it->second;
                        s.size = static_cast<u32>(encoded->code.size());
                    }
                }
                sites.push_back(s);
            }
        }
    }

    // Group equal windows by (length, kind, hash); verify equality against the group's first.
    struct key_t {
        u32 length;
        bool tail;
        u64 hash;
        bool operator==(const key_t&) const = default;
    };
    struct key_hash {
        usize operator()(const key_t& k) const {
            return std::hash<u64>{}(k.hash * 31 + k.length * 2 + (k.tail ? 1 : 0));
        }
    };
    std::unordered_map<key_t, std::vector<usize>, key_hash> groups;
    for (usize start = 0; start < sites.size(); ++start) {
        u64 hash = 1469598103934665603ULL;
        bool movable_by_call = true;
        for (u32 length = 1; length <= max_length && start + length <= sites.size(); ++length) {
            const site& last = sites[start + length - 1];
            if (last.where == placement::never) {
                break;
            }
            hash = (hash ^ last.id) * 1099511628211ULL;
            movable_by_call = movable_by_call && last.where == placement::anywhere;
            bool tail =
                last.block_end &&
                static_cast<op>(last.fn->blocks()[last.block].instrs[last.index].op) == op::ret;
            if (length >= 2 && (movable_by_call || tail)) {
                groups[{length, tail, hash}].push_back(start);
            }
            if (last.block_end) {
                break;
            }
        }
    }

    std::vector<candidate> candidates;
    for (auto& [key, starts] : groups) {
        if (starts.size() < 2) {
            continue;
        }
        auto same = [&](usize a, usize b) {
            for (u32 n = 0; n < key.length; ++n) {
                if (sites[a + n].id != sites[b + n].id) {
                    return false;
                }
            }
            return true;
        };
        candidate c{key.length, key.tail, {}, 0};
        usize next_free = 0;
        for (usize s : starts) { // starts are increasing
            if (s >= next_free && same(s, starts[0])) {
                c.starts.push_back(s);
                next_free = s + key.length;
            }
        }
        u32 bytes = 0;
        for (u32 n = 0; n < key.length; ++n) {
            bytes += sites[starts[0] + n].size;
        }
        c.savings = savings_of(bytes, c.starts.size(), c.tail);
        if (c.starts.size() >= 2 && c.savings > 0) {
            candidates.push_back(std::move(c));
        }
    }
    std::ranges::sort(candidates, [](const candidate& a, const candidate& b) {
        if (a.savings != b.savings) {
            return a.savings > b.savings;
        }
        if (a.length != b.length) {
            return a.length > b.length;
        }
        return a.starts.front() < b.starts.front();
    });

    // Greedy: the most profitable first, keeping only occurrences nothing else took.
    struct replacement {
        usize start;
        u32 length;
        u32 symbol;
        bool tail;
    };
    std::vector<replacement> replacements;
    std::vector<bool> taken(sites.size(), false);
    usize outlined = 0;
    for (const candidate& c : candidates) {
        std::vector<usize> free;
        for (usize s : c.starts) {
            if (std::none_of(taken.begin() + static_cast<std::ptrdiff_t>(s),
                             taken.begin() + static_cast<std::ptrdiff_t>(s + c.length),
                             [](bool t) { return t; })) {
                free.push_back(s);
            }
        }
        u32 bytes = 0;
        for (u32 n = 0; n < c.length; ++n) {
            bytes += sites[c.starts[0] + n].size;
        }
        if (free.size() < 2 || savings_of(bytes, free.size(), c.tail) <= 0) {
            continue;
        }
        std::string name = "__alpine_outlined_" + std::to_string(outlined++);
        u32 symbol = m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->set_global(false);
        f->add_block("entry");
        const site& first = sites[free[0]];
        const auto& source = first.fn->blocks()[first.block].instrs;
        for (u32 n = 0; n < c.length; ++n) {
            f->blocks()[0].instrs.push_back(source[first.index + n]);
        }
        if (!c.tail) {
            f->blocks()[0].instrs.push_back(make(op::ret, {}));
        }
        for (usize s : free) {
            std::fill(taken.begin() + static_cast<std::ptrdiff_t>(s),
                      taken.begin() + static_cast<std::ptrdiff_t>(s + c.length), true);
            replacements.push_back({s, c.length, symbol, c.tail});
        }
        m.functions.push_back(std::move(f));
    }

    // Replace from the back of each block, so earlier indices stay valid.
    std::ranges::sort(replacements,
                      [](const replacement& a, const replacement& b) { return a.start > b.start; });
    for (const replacement& r : replacements) {
        const site& s = sites[r.start];
        auto& code = s.fn->blocks()[s.block].instrs;
        auto at = code.begin() + static_cast<std::ptrdiff_t>(s.index);
        code.erase(at, at + static_cast<std::ptrdiff_t>(r.length));
        code.insert(code.begin() + static_cast<std::ptrdiff_t>(s.index),
                    make(r.tail ? op::jmp : op::call, {operand::symbol_ref(r.symbol)}));
    }
    return outlined;
}

} // namespace alpine::x86
