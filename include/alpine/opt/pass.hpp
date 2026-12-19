#pragma once

#include "alpine/lil/ir.hpp"

#include <expected>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alpine::opt {

/// Identifies an analysis: the address of a variable that exists once per analysis type.
using analysis_key = const void*;

template <class Analysis>
analysis_key key_of() {
    static const char key = 0;
    return &key;
}

/// What a pass left valid. Analyses that are not preserved are dropped from the cache.
class preserved_analyses {
public:
    [[nodiscard]] static preserved_analyses all() {
        preserved_analyses p;
        p.all_ = true;
        return p;
    }
    [[nodiscard]] static preserved_analyses none() { return {}; }

    template <class Analysis>
    preserved_analyses& preserve() {
        keys_.insert(key_of<Analysis>());
        return *this;
    }
    /// Keeps every analysis that depends only on the control-flow graph (blocks and edges),
    /// such as dominators: for passes that change instructions but not branches.
    preserved_analyses& preserve_cfg() {
        cfg_ = true;
        return *this;
    }

    [[nodiscard]] bool preserves(analysis_key key, bool cfg_only) const {
        return all_ || keys_.contains(key) || (cfg_ && cfg_only);
    }
    [[nodiscard]] bool preserves_all() const { return all_; }
    /// Keeps only what both preserve.
    void intersect(const preserved_analyses& other);

private:
    bool all_ = false;
    bool cfg_ = false;
    std::set<analysis_key> keys_;
};

/// Computes function analyses on demand and caches them until a pass invalidates them.
///
/// An analysis is a type with a `result` type, a `static constexpr bool cfg_only`, and
/// `static result run(lil::function&, analysis_manager&)`.
class analysis_manager {
public:
    template <class Analysis>
    [[nodiscard]] const typename Analysis::result& get(lil::function& f) {
        std::unique_ptr<entry>& slot = cache_[{&f, key_of<Analysis>()}];
        if (slot == nullptr) {
            slot = std::make_unique<holder<typename Analysis::result>>(Analysis::run(f, *this),
                                                                       Analysis::cfg_only);
        }
        return static_cast<holder<typename Analysis::result>*>(slot.get())->value;
    }

    /// Drops the analyses of f that pa does not preserve.
    void invalidate(const lil::function& f, const preserved_analyses& pa);
    /// Drops the analyses of every function that pa does not preserve.
    void invalidate(const preserved_analyses& pa);
    void clear() { cache_.clear(); }

private:
    struct entry {
        explicit entry(bool c) : cfg_only(c) {}
        virtual ~entry() = default;
        bool cfg_only;
    };
    template <class T>
    struct holder final : entry {
        holder(T v, bool c) : entry(c), value(std::move(v)) {}
        T value;
    };

    std::map<std::pair<const lil::function*, analysis_key>, std::unique_ptr<entry>> cache_;
};

class function_pass {
public:
    virtual ~function_pass() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    /// Transforms a function definition and says which analyses are still valid.
    virtual preserved_analyses run(lil::function& f, analysis_manager& am) = 0;
};

class module_pass {
public:
    virtual ~module_pass() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual preserved_analyses run(lil::module& m, analysis_manager& am) = 0;
};

/// Runs passes over a module in order. Function passes run on each function definition.
class pass_manager {
public:
    void add(std::unique_ptr<module_pass> pass) { passes_.push_back(std::move(pass)); }
    void add(std::unique_ptr<function_pass> pass);

    /// Verifies the module after each pass, and reports the first pass that breaks it.
    void set_verify_each(bool on) { verify_each_ = on; }

    std::expected<void, std::string> run(lil::module& m);

    [[nodiscard]] std::vector<std::string_view> pass_names() const;
    [[nodiscard]] bool empty() const { return passes_.empty(); }

private:
    std::vector<std::unique_ptr<module_pass>> passes_;
    bool verify_each_ = false;
};

/// Optimization levels. Each is a named pipeline.
enum class level : u8 { o0, o1, o2, o3, os, oz };

/// The pipeline of an optimization level (see docs/optimization.md for the passes of each).
/// It optimizes LIL only: pick the backend's level separately (codegen::options::opt).
[[nodiscard]] pass_manager default_pipeline(level l);

/// Parses a textual pipeline: pass names and level names (`O0`..`O3`, `Os`, `Oz`) separated by
/// commas, such as "simplify-cfg,dce" or "O1,dce".
[[nodiscard]] std::expected<pass_manager, std::string> parse_pipeline(std::string_view text);

/// The names of every registered pass, sorted.
[[nodiscard]] std::vector<std::string_view> registered_passes();

} // namespace alpine::opt
