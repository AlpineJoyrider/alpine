#pragma once

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/alias.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::opt {

/// One version of memory in a function's memory SSA form.
///
/// - The **entry** version is memory as the function finds it.
/// - A **def** is an instruction that may change memory: a store, a call, or a volatile load.
///   It makes a new version from the one before it.
/// - A **use** is an instruction that reads memory without changing it: a load, or a `ret`,
///   which hands memory back to the caller. It reads the version before it.
/// - A **phi** merges the versions arriving on a block's incoming edges.
class memory_access {
public:
    enum class kind : u8 { entry, def, use, phi };

    [[nodiscard]] kind which() const { return kind_; }
    [[nodiscard]] bool is_def() const { return kind_ == kind::def; }
    [[nodiscard]] bool is_use() const { return kind_ == kind::use; }
    [[nodiscard]] bool is_phi() const { return kind_ == kind::phi; }
    [[nodiscard]] bool is_entry() const { return kind_ == kind::entry; }
    /// The instruction of a def or use.
    [[nodiscard]] lil::instruction* inst() const { return inst_; }
    /// The block of a def, use or phi; the entry block for the entry version.
    [[nodiscard]] lil::basic_block* block() const { return block_; }
    /// The version a def or use starts from.
    [[nodiscard]] memory_access* defining() const { return defining_; }
    /// A phi's versions, one for each predecessor edge (in lil::predecessors order).
    [[nodiscard]] const std::vector<memory_access*>& incoming() const { return incoming_; }
    [[nodiscard]] const std::vector<lil::basic_block*>& incoming_blocks() const {
        return incoming_blocks_;
    }
    /// The defs, uses and phis that start from this version, without duplicates.
    [[nodiscard]] const std::vector<memory_access*>& users() const { return users_; }
    /// Numbers the versions (entry, defs and phis) in creation order: the entry version is 0.
    /// Uses are not versions and have 0.
    [[nodiscard]] u32 id() const { return id_; }

private:
    friend class memory_ssa;

    kind kind_ = kind::entry;
    lil::instruction* inst_ = nullptr;
    lil::basic_block* block_ = nullptr;
    memory_access* defining_ = nullptr;
    std::vector<memory_access*> incoming_;
    std::vector<lil::basic_block*> incoming_blocks_;
    std::vector<memory_access*> users_;
    u32 id_ = 0;
};

/// Memory SSA: every instruction that touches memory is linked to the version of memory it
/// starts from, with phis where versions meet (at the iterated dominance frontier of the
/// blocks with defs). Built in one pass over the dominator tree; it does not follow changes to
/// the function.
class memory_ssa {
public:
    memory_ssa(const lil::function& f, const lil::dominator_tree& dom);

    /// The def or use of an instruction, or null.
    [[nodiscard]] memory_access* access_of(const lil::instruction* i) const;
    /// The phi at the start of a block, or null.
    [[nodiscard]] memory_access* phi_of(const lil::basic_block* b) const;
    [[nodiscard]] memory_access* entry() const { return entry_; }
    /// The version of memory when a block ends.
    [[nodiscard]] memory_access* at_end(const lil::basic_block* b) const;

    /// The nearest version at or above `version` made by an access that may write loc: a def
    /// that may write it, the entry version, or a phi whose incoming versions do not lead to
    /// one such def. Walks through a phi only when loc's pointer is defined in a block that
    /// strictly dominates the phi's, so that it names the same address on every path.
    [[nodiscard]] memory_access* clobbering(memory_access* version, const memory_location& loc,
                                            const alias_analysis& aa) const;

    /// Whether v names the same value throughout block b and everything b reaches before v
    /// is computed again: it is a constant, global or argument, or it is defined in a block
    /// that strictly dominates b. A walk through b's phi relies on this for its address.
    [[nodiscard]] bool fixed_over(const lil::value* v, const lil::basic_block* b) const;

    /// The function's text with each version noted before the instruction or block that makes
    /// or uses it, as `; 3 = def(2)`, `; use(3)` or `; 4 = phi(entry: 1, loop: 3)`.
    [[nodiscard]] std::string print() const;

private:
    memory_access* make(memory_access::kind k, lil::basic_block* b, lil::instruction* i);
    memory_access* walk(memory_access* version, const memory_location& loc,
                        const alias_analysis& aa, std::vector<memory_access*>& visiting,
                        usize& budget) const;

    const lil::function* function_;
    lil::dominator_tree dom_; ///< A copy, so the walker does not depend on the cache.
    std::vector<std::unique_ptr<memory_access>> accesses_;
    memory_access* entry_ = nullptr;
    u32 versions_ = 0;
    std::unordered_map<const lil::instruction*, memory_access*> by_instruction_;
    std::unordered_map<const lil::basic_block*, memory_access*> phis_;
    std::unordered_map<const lil::basic_block*, memory_access*> ends_;
};

/// Whether the instruction may change memory (a def in memory SSA).
[[nodiscard]] bool writes_memory(const lil::instruction& i);
/// Whether the instruction is a use in memory SSA: a non-volatile load or a `ret`.
[[nodiscard]] bool reads_memory_only(const lil::instruction& i);

} // namespace alpine::opt
