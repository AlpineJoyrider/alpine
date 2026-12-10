#include "alpine/lil/parser.hpp"

#include "alpine/lil/builder.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::lil {

namespace {

enum class token_kind : u8 {
    end,
    identifier, ///< Bare word: keywords, opcodes, types, labels.
    local,      ///< %name
    global,     ///< @name
    number,     ///< Integer or float literal, possibly negative.
    string,     ///< "text", already unescaped.
    c_string,   ///< c"bytes", already unescaped.
    lparen,
    rparen,
    lbrace,
    rbrace,
    lbracket,
    rbracket,
    langle,
    rangle,
    comma,
    colon,
    equals,
    arrow,
    ellipsis,
    plus,
    error,
};

struct token {
    token_kind kind = token_kind::end;
    bool line_start = false; ///< First token on its line.
    u32 offset = 0;
    std::string text; ///< Identifier, name (without sigil), literal text, or string contents.
};

bool is_word_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c == '.';
}

bool is_word_char(char c) {
    return is_word_start(c) || (c >= '0' && c <= '9');
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

class lexer {
public:
    explicit lexer(std::string_view text) : text_(text) {}

    std::vector<token> run() {
        std::vector<token> tokens;
        bool line_start = true;
        while (true) {
            while (pos_ < text_.size()) {
                char c = text_[pos_];
                if (c == '\n') {
                    line_start = true;
                    ++pos_;
                } else if (c == ' ' || c == '\t' || c == '\r') {
                    ++pos_;
                } else if (c == ';') {
                    while (pos_ < text_.size() && text_[pos_] != '\n') {
                        ++pos_;
                    }
                } else {
                    break;
                }
            }
            token t = next();
            t.line_start = line_start;
            line_start = false;
            bool done = t.kind == token_kind::end || t.kind == token_kind::error;
            tokens.push_back(std::move(t));
            if (done) {
                break;
            }
        }
        return tokens;
    }

private:
    token make(token_kind kind, u32 start, std::string text = {}) {
        return {kind, false, start, std::move(text)};
    }

    bool read_quoted(std::string& out) {
        ++pos_; // opening quote
        while (pos_ < text_.size() && text_[pos_] != '"') {
            char c = text_[pos_];
            if (c == '\n') {
                return false;
            }
            if (c == '\\') {
                if (pos_ + 2 >= text_.size()) {
                    return false;
                }
                int high = hex_value(text_[pos_ + 1]);
                int low = hex_value(text_[pos_ + 2]);
                if (high < 0 || low < 0) {
                    return false;
                }
                out += static_cast<char>(high * 16 + low);
                pos_ += 3;
            } else {
                out += c;
                ++pos_;
            }
        }
        if (pos_ >= text_.size()) {
            return false;
        }
        ++pos_; // closing quote
        return true;
    }

    token read_name(token_kind kind, u32 start) {
        ++pos_; // sigil
        std::string name;
        if (pos_ < text_.size() && text_[pos_] == '"') {
            if (!read_quoted(name)) {
                return make(token_kind::error, start, "unterminated quoted name");
            }
            return make(kind, start, std::move(name));
        }
        usize begin = pos_;
        while (pos_ < text_.size() && is_word_char(text_[pos_])) {
            ++pos_;
        }
        if (pos_ == begin) {
            return make(token_kind::error, start, "expected a name after the sigil");
        }
        return make(kind, start, std::string(text_.substr(begin, pos_ - begin)));
    }

    token read_number(u32 start) {
        usize begin = pos_;
        if (text_[pos_] == '-') {
            ++pos_;
        }
        if (text_.substr(pos_, 3) == "inf" || text_.substr(pos_, 3) == "nan") {
            pos_ += 3;
            return make(token_kind::number, start, std::string(text_.substr(begin, pos_ - begin)));
        }
        if (text_.substr(pos_, 2) == "0x") {
            pos_ += 2;
            while (pos_ < text_.size() && (hex_value(text_[pos_]) >= 0 || text_[pos_] == '_')) {
                ++pos_;
            }
        } else {
            while (pos_ < text_.size() && (is_digit(text_[pos_]) || text_[pos_] == '_')) {
                ++pos_;
            }
            if (pos_ < text_.size() && text_[pos_] == '.' && pos_ + 1 < text_.size() &&
                is_digit(text_[pos_ + 1])) {
                ++pos_;
                while (pos_ < text_.size() && is_digit(text_[pos_])) {
                    ++pos_;
                }
            }
            if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
                usize save = pos_;
                ++pos_;
                if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                    ++pos_;
                }
                if (pos_ < text_.size() && is_digit(text_[pos_])) {
                    while (pos_ < text_.size() && is_digit(text_[pos_])) {
                        ++pos_;
                    }
                } else {
                    pos_ = save;
                }
            }
        }
        std::string_view digits = text_.substr(begin, pos_ - begin);
        if (digits == "-" || digits == "-0x" || digits == "0x") {
            return make(token_kind::error, start, "malformed number");
        }
        return make(token_kind::number, start, std::string(digits));
    }

    token next() {
        auto start = static_cast<u32>(pos_);
        if (pos_ >= text_.size()) {
            return make(token_kind::end, start);
        }
        char c = text_[pos_];
        char next_char = pos_ + 1 < text_.size() ? text_[pos_ + 1] : '\0';
        switch (c) {
        case '(':
            ++pos_;
            return make(token_kind::lparen, start);
        case ')':
            ++pos_;
            return make(token_kind::rparen, start);
        case '{':
            ++pos_;
            return make(token_kind::lbrace, start);
        case '}':
            ++pos_;
            return make(token_kind::rbrace, start);
        case '[':
            ++pos_;
            return make(token_kind::lbracket, start);
        case ']':
            ++pos_;
            return make(token_kind::rbracket, start);
        case '<':
            ++pos_;
            return make(token_kind::langle, start);
        case '>':
            ++pos_;
            return make(token_kind::rangle, start);
        case ',':
            ++pos_;
            return make(token_kind::comma, start);
        case ':':
            ++pos_;
            return make(token_kind::colon, start);
        case '=':
            ++pos_;
            return make(token_kind::equals, start);
        case '%':
            return read_name(token_kind::local, start);
        case '@':
            return read_name(token_kind::global, start);
        case '"': {
            std::string s;
            if (!read_quoted(s)) {
                return make(token_kind::error, start, "unterminated string");
            }
            return make(token_kind::string, start, std::move(s));
        }
        default:
            break;
        }
        if (c == '-' && next_char == '>') {
            pos_ += 2;
            return make(token_kind::arrow, start);
        }
        if (c == '+' && !is_digit(next_char)) {
            ++pos_;
            return make(token_kind::plus, start);
        }
        if (c == '.' && text_.substr(pos_, 3) == "...") {
            pos_ += 3;
            return make(token_kind::ellipsis, start);
        }
        if (c == 'c' && next_char == '"') {
            ++pos_;
            std::string s;
            if (!read_quoted(s)) {
                return make(token_kind::error, start, "unterminated string");
            }
            return make(token_kind::c_string, start, std::move(s));
        }
        if (is_digit(c) ||
            (c == '-' && (is_digit(next_char) || next_char == 'i' || next_char == 'n'))) {
            return read_number(start);
        }
        if (is_word_start(c)) {
            usize begin = pos_;
            while (pos_ < text_.size() && is_word_char(text_[pos_])) {
                ++pos_;
            }
            return make(token_kind::identifier, start,
                        std::string(text_.substr(begin, pos_ - begin)));
        }
        ++pos_;
        return make(token_kind::error, start, std::string("unexpected character '") + c + "'");
    }

    std::string_view text_;
    usize pos_ = 0;
};

const char* describe(token_kind kind) {
    switch (kind) {
    case token_kind::end:
        return "end of file";
    case token_kind::identifier:
        return "identifier";
    case token_kind::local:
        return "local name";
    case token_kind::global:
        return "global name";
    case token_kind::number:
        return "number";
    case token_kind::string:
        return "string";
    case token_kind::c_string:
        return "byte string";
    case token_kind::lparen:
        return "'('";
    case token_kind::rparen:
        return "')'";
    case token_kind::lbrace:
        return "'{'";
    case token_kind::rbrace:
        return "'}'";
    case token_kind::lbracket:
        return "'['";
    case token_kind::rbracket:
        return "']'";
    case token_kind::langle:
        return "'<'";
    case token_kind::rangle:
        return "'>'";
    case token_kind::comma:
        return "','";
    case token_kind::colon:
        return "':'";
    case token_kind::equals:
        return "'='";
    case token_kind::arrow:
        return "'->'";
    case token_kind::ellipsis:
        return "'...'";
    case token_kind::plus:
        return "'+'";
    case token_kind::error:
        return "invalid token";
    }
    return "token";
}

/// A global or function header found in the first pass, with its body still to parse.
struct pending_global {
    global_variable* var = nullptr;
    usize init_start = 0; ///< Token index of the initializer, or 0 if none.
};

struct pending_function {
    function* fn = nullptr;
    std::vector<std::string> arg_names;
    std::vector<u32> arg_offsets;
    usize body_start = 0; ///< Token index after '{'.
    usize body_end = 0;   ///< Token index of the closing '}'.
};

class parser {
public:
    parser(alpine::context& ctx, const source_manager& sources, u32 file, diagnostic_engine& diags)
        : ctx_(ctx), file_(file), diags_(diags), text_(sources.text(file)) {}

    std::unique_ptr<module> run() {
        tokens_ = lexer(text_).run();
        if (tokens_.back().kind == token_kind::error) {
            error_at(tokens_.back(), tokens_.back().text);
            return nullptr;
        }
        module_ = std::make_unique<module>(ctx_, "module");
        if (!parse_headers()) {
            return nullptr;
        }
        for (pending_global& g : globals_) {
            if (g.init_start != 0 && !parse_initializer(g)) {
                return nullptr;
            }
        }
        for (pending_function& f : functions_) {
            if (f.body_start != 0 && !parse_body(f)) {
                return nullptr;
            }
        }
        return std::move(module_);
    }

private:
    // ---- Token helpers -------------------------------------------------------------------

    const token& peek(usize ahead = 0) const {
        usize index = std::min(pos_ + ahead, tokens_.size() - 1);
        return tokens_[index];
    }
    const token& advance() {
        const token& t = peek();
        if (pos_ < tokens_.size() - 1) {
            ++pos_;
        }
        return t;
    }
    bool at(token_kind kind) const { return peek().kind == kind; }
    bool at_word(std::string_view word) const {
        return peek().kind == token_kind::identifier && peek().text == word;
    }
    bool accept(token_kind kind) {
        if (at(kind)) {
            advance();
            return true;
        }
        return false;
    }
    bool accept_word(std::string_view word) {
        if (at_word(word)) {
            advance();
            return true;
        }
        return false;
    }
    /// True at the start of a new statement or the end of a body.
    bool at_statement_end() const {
        return peek().line_start || at(token_kind::rbrace) || at(token_kind::end);
    }

    source_location location(const token& t) const { return {file_, t.offset}; }

    bool error_at(const token& t, std::string message) {
        if (!failed_) {
            diags_.error(location(t), std::move(message));
        }
        failed_ = true;
        return false;
    }
    bool error(std::string message) { return error_at(peek(), std::move(message)); }

    bool expect(token_kind kind) {
        if (accept(kind)) {
            return true;
        }
        return error(std::string("expected ") + describe(kind) + ", found " +
                     describe(peek().kind));
    }
    bool expect_word(std::string_view word) {
        if (accept_word(word)) {
            return true;
        }
        return error("expected '" + std::string(word) + "'");
    }

    // ---- Types ---------------------------------------------------------------------------

    std::optional<u64> parse_count() {
        if (!at(token_kind::number)) {
            error("expected a count");
            return std::nullopt;
        }
        const token& t = advance();
        u64 value = 0;
        auto [end, ec] = std::from_chars(t.text.data(), t.text.data() + t.text.size(), value);
        if (ec != std::errc{} || end != t.text.data() + t.text.size()) {
            error_at(t, "invalid count '" + t.text + "'");
            return std::nullopt;
        }
        return value;
    }

    const type* parse_type() {
        type_table& types = module_->types();
        const token& t = peek();
        if (t.kind == token_kind::identifier) {
            std::string_view word = t.text;
            if (word == "void") {
                advance();
                return types.void_type();
            }
            if (word == "ptr") {
                advance();
                return types.ptr();
            }
            if (word == "f16" || word == "bf16" || word == "f32" || word == "f64" ||
                word == "f128") {
                advance();
                if (word == "f16") {
                    return types.floating(float_format::f16);
                }
                if (word == "bf16") {
                    return types.floating(float_format::bf16);
                }
                if (word == "f32") {
                    return types.f32();
                }
                if (word == "f64") {
                    return types.f64();
                }
                return types.floating(float_format::f128);
            }
            if (word.size() > 1 && word[0] == 'i') {
                u32 width = 0;
                auto [end, ec] = std::from_chars(word.data() + 1, word.data() + word.size(), width);
                if (ec == std::errc{} && end == word.data() + word.size()) {
                    if (width < 1 || width > apint::max_width) {
                        error("integer width must be between 1 and 65535");
                        return nullptr;
                    }
                    advance();
                    return types.integer(width);
                }
            }
            if (word == "fun") {
                advance();
                return parse_function_type();
            }
            if (word == "union") {
                advance();
                if (!at(token_kind::lbrace)) {
                    error("expected '{' after 'union'");
                    return nullptr;
                }
                return parse_struct_type(false, true);
            }
            error("unknown type '" + t.text + "'");
            return nullptr;
        }
        if (t.kind == token_kind::lbracket || t.kind == token_kind::langle) {
            bool is_vector = t.kind == token_kind::langle;
            advance();
            if (is_vector && at(token_kind::lbrace)) {
                return parse_struct_type(true);
            }
            std::optional<u64> count = parse_count();
            if (!count || !expect_word("x")) {
                return nullptr;
            }
            const type* element = parse_type();
            if (element == nullptr) {
                return nullptr;
            }
            if (!expect(is_vector ? token_kind::rangle : token_kind::rbracket)) {
                return nullptr;
            }
            if (is_vector) {
                if (!element->is_scalar() || *count == 0) {
                    error_at(t, "vector elements must be integers, floats or pointers, and the "
                                "count nonzero");
                    return nullptr;
                }
                return types.vector(element, *count);
            }
            if (!element->is_sized()) {
                error_at(t, "array elements must be sized");
                return nullptr;
            }
            return types.array(element, *count);
        }
        if (t.kind == token_kind::lbrace) {
            return parse_struct_type(false);
        }
        error(std::string("expected a type, found ") + describe(t.kind));
        return nullptr;
    }

    const type* parse_struct_type(bool packed, bool is_union = false) {
        expect(token_kind::lbrace);
        std::vector<const type*> fields;
        if (!at(token_kind::rbrace)) {
            do {
                const type* field = parse_type();
                if (field == nullptr) {
                    return nullptr;
                }
                if (!field->is_sized()) {
                    error(is_union ? "union members must be sized" : "struct fields must be sized");
                    return nullptr;
                }
                fields.push_back(field);
            } while (accept(token_kind::comma));
        }
        if (!expect(token_kind::rbrace)) {
            return nullptr;
        }
        if (packed && !expect(token_kind::rangle)) {
            return nullptr;
        }
        if (is_union) {
            if (fields.empty()) {
                error("a union needs at least one member");
                return nullptr;
            }
            return module_->types().union_(fields);
        }
        return module_->types().structure(fields, packed);
    }

    const type* parse_function_type() {
        if (!expect(token_kind::lparen)) {
            return nullptr;
        }
        std::vector<const type*> params;
        bool variadic = false;
        if (!at(token_kind::rparen)) {
            do {
                if (accept(token_kind::ellipsis)) {
                    variadic = true;
                    break;
                }
                const type* param = parse_type();
                if (param == nullptr) {
                    return nullptr;
                }
                params.push_back(param);
            } while (accept(token_kind::comma));
        }
        if (!expect(token_kind::rparen) || !expect(token_kind::arrow)) {
            return nullptr;
        }
        const type* result = parse_type();
        if (result == nullptr) {
            return nullptr;
        }
        return module_->types().function(result, params, variadic);
    }

    // ---- Module headers ------------------------------------------------------------------

    bool parse_headers() {
        while (!at(token_kind::end)) {
            if (!peek().line_start && pos_ != 0) {
                return error("expected a new line before the next declaration");
            }
            if (accept_word("module")) {
                if (!at(token_kind::string)) {
                    return error("expected the module name as a string");
                }
                module_->set_name(advance().text);
                continue;
            }
            if (accept_word("target")) {
                if (!at(token_kind::string)) {
                    return error("expected the target triple as a string");
                }
                const token& t = advance();
                std::optional<triple> target = triple::parse(t.text);
                if (!target) {
                    return error_at(t, "unknown target '" + t.text + "'");
                }
                module_->set_target(*target);
                continue;
            }
            if (accept_word("cpu")) {
                if (!at(token_kind::string)) {
                    return error("expected the CPU name as a string");
                }
                const token& t = advance();
                std::optional<alpine::cpu> c =
                    t.text == "native" ? std::nullopt : alpine::cpu::parse(t.text);
                if (!c) {
                    return error_at(t, "unknown CPU '" + t.text + "'");
                }
                module_->set_cpu(*c);
                continue;
            }
            const token& start = peek();
            bool is_export = accept_word("export");
            bool is_extern = !is_export && accept_word("extern");
            bool noinline = accept_word("noinline");
            if (at_word("func")) {
                advance();
                if (!parse_function_header(start, is_export, is_extern)) {
                    return false;
                }
                functions_.back().fn->set_noinline(noinline);
            } else if (noinline) {
                return error("expected 'func' after 'noinline'");
            } else if (at_word("global") || at_word("const")) {
                bool is_const = advance().text == "const";
                if (!parse_global_header(start, is_export, is_extern, is_const)) {
                    return false;
                }
            } else {
                return error("expected 'func', 'global', 'const', 'module' or 'target'");
            }
        }
        return true;
    }

    bool check_new_symbol(const token& name) {
        if (module_->find_global(name.text) != nullptr) {
            return error_at(name, "'@" + name.text + "' is already defined");
        }
        return true;
    }

    bool parse_global_header(const token& start, bool is_export, bool is_extern, bool is_const) {
        if (!at(token_kind::global)) {
            return error("expected a global name");
        }
        const token& name = advance();
        if (!check_new_symbol(name) || !expect(token_kind::colon)) {
            return false;
        }
        const type* value_type = parse_type();
        if (value_type == nullptr) {
            return false;
        }
        if (!value_type->is_sized()) {
            return error_at(start, "a global's type must be sized");
        }
        linkage l = is_export || is_extern ? linkage::external : linkage::internal;
        global_variable* g = module_->create_global(name.text, value_type, l, is_const);
        pending_global pending{g, 0};
        if (accept(token_kind::equals)) {
            if (is_extern) {
                return error("an extern global cannot have an initializer");
            }
            pending.init_start = pos_;
            // Skip to the end of the initializer; it is parsed once every symbol is known.
            // Commas inside brackets (a list of pointers) belong to the initializer.
            int depth = 0;
            while (!at_statement_end() && (depth > 0 || !at(token_kind::comma))) {
                if (at(token_kind::lbracket)) {
                    ++depth;
                } else if (at(token_kind::rbracket)) {
                    --depth;
                }
                advance();
            }
        } else if (!is_extern) {
            return error_at(start, "a global needs an initializer, or must be declared 'extern'");
        }
        if (accept(token_kind::comma)) {
            if (!expect_word("align")) {
                return false;
            }
            std::optional<u64> align = parse_count();
            if (!align) {
                return false;
            }
            g->set_align(*align);
        }
        globals_.push_back(pending);
        return true;
    }

    bool parse_function_header(const token& start, bool is_export, bool is_extern) {
        if (!at(token_kind::global)) {
            return error("expected a function name");
        }
        const token& name = advance();
        if (!check_new_symbol(name) || !expect(token_kind::lparen)) {
            return false;
        }
        std::vector<const type*> params;
        pending_function pending;
        bool variadic = false;
        if (!at(token_kind::rparen)) {
            do {
                if (accept(token_kind::ellipsis)) {
                    variadic = true;
                    break;
                }
                const type* param = parse_type();
                if (param == nullptr) {
                    return false;
                }
                if (!param->is_first_class() && !param->is_aggregate()) {
                    return error(
                        "parameters must be integers, floats, pointers, vectors or aggregates");
                }
                params.push_back(param);
                if (at(token_kind::local)) {
                    pending.arg_offsets.push_back(peek().offset);
                    pending.arg_names.push_back(advance().text);
                } else {
                    pending.arg_offsets.push_back(peek().offset);
                    pending.arg_names.emplace_back();
                }
            } while (accept(token_kind::comma));
        }
        if (!expect(token_kind::rparen)) {
            return false;
        }
        const type* result = module_->types().void_type();
        if (accept(token_kind::arrow)) {
            result = parse_type();
            if (result == nullptr) {
                return false;
            }
            if (!result->is_void() && !result->is_first_class() && !result->is_aggregate()) {
                return error(
                    "return types must be void, integers, floats, pointers, vectors or aggregates");
            }
        }
        const type* signature = module_->types().function(result, params, variadic);
        linkage l = is_export || is_extern ? linkage::external : linkage::internal;
        pending.fn = module_->create_function(name.text, signature, l);
        pending.fn->set_location(location(start));
        if (at(token_kind::lbrace)) {
            if (is_extern) {
                return error("an extern function cannot have a body");
            }
            advance();
            pending.body_start = pos_;
            usize depth = 1;
            while (depth != 0) {
                if (at(token_kind::end)) {
                    return error_at(start, "function body is not closed with '}'");
                }
                if (at(token_kind::lbrace)) {
                    ++depth;
                } else if (at(token_kind::rbrace)) {
                    --depth;
                }
                if (depth != 0) {
                    advance();
                }
            }
            pending.body_end = pos_;
            advance();
        } else if (!is_extern) {
            return error_at(start, "a function needs a body, or must be declared 'extern'");
        }
        functions_.push_back(std::move(pending));
        return true;
    }

    // ---- Constants -----------------------------------------------------------------------

    value* parse_constant(const type* expected) {
        const token& t = peek();
        if (t.kind == token_kind::identifier) {
            if (t.text == "poison") {
                advance();
                return module_->get_poison(expected);
            }
            if (t.text == "null") {
                if (!expected->is_pointer()) {
                    error("'null' needs a pointer type, not " + expected->to_string());
                    return nullptr;
                }
                advance();
                return module_->get_null();
            }
            if ((t.text == "inf" || t.text == "nan") && expected->is_float()) {
                advance();
                return module_->get_float(expected, t.text == "inf" ? INFINITY : NAN);
            }
            if (t.text == "true" || t.text == "false") {
                if (!expected->is_bool()) {
                    error("'" + t.text + "' needs type i1, not " + expected->to_string());
                    return nullptr;
                }
                advance();
                return module_->get_bool(t.text == "true");
            }
        }
        if (t.kind == token_kind::langle && expected->is_vector()) {
            // <a, b, c, d>: one constant per lane, each of the element type.
            advance();
            std::vector<value*> lanes;
            while (true) {
                value* lane = parse_constant(expected->element());
                if (lane == nullptr) {
                    return nullptr;
                }
                lanes.push_back(lane);
                if (at(token_kind::comma)) {
                    advance();
                    continue;
                }
                if (!expect(token_kind::rangle)) {
                    return nullptr;
                }
                break;
            }
            if (lanes.size() != expected->count()) {
                error("a " + expected->to_string() + " constant needs " +
                      std::to_string(expected->count()) + " lanes, not " +
                      std::to_string(lanes.size()));
                return nullptr;
            }
            return module_->get_vector(expected, lanes);
        }
        if (t.kind == token_kind::global) {
            global_value* g = module_->find_global(t.text);
            if (g == nullptr) {
                error("unknown global '@" + t.text + "'");
                return nullptr;
            }
            if (!expected->is_pointer()) {
                error("'@" + t.text + "' is a pointer, but " + expected->to_string() +
                      " is expected");
                return nullptr;
            }
            advance();
            return g;
        }
        if (t.kind != token_kind::number) {
            error(std::string("expected a value, found ") + describe(t.kind));
            return nullptr;
        }
        advance();
        if (expected->is_integer()) {
            std::string_view digits = t.text;
            bool negative = !digits.empty() && digits[0] == '-';
            std::string_view body = negative ? digits.substr(1) : digits;
            unsigned radix = 10;
            if (body.starts_with("0x")) {
                radix = 16;
                body.remove_prefix(2);
            }
            std::string normalized = negative ? "-" + std::string(body) : std::string(body);
            std::optional<apint> v = apint::parse(normalized, expected->integer_width(), radix);
            if (!v) {
                error_at(t, "'" + t.text + "' is not a valid " + expected->to_string());
                return nullptr;
            }
            return module_->get_int(expected, *v);
        }
        if (expected->is_float()) {
            return parse_float_literal(t, expected);
        }
        error_at(t, "a number cannot have type " + expected->to_string());
        return nullptr;
    }

    value* parse_float_literal(const token& t, const type* expected) {
        std::string_view text = t.text;
        u32 width = expected->scalar_bits();
        if (text.starts_with("0x")) {
            std::optional<apint> bits = apint::parse(text.substr(2), width, 16);
            if (!bits) {
                error_at(t, "'" + t.text + "' does not fit in " + expected->to_string());
                return nullptr;
            }
            return module_->get_float_bits(expected, *bits);
        }
        bool negative = text.starts_with('-');
        std::string_view magnitude = negative ? text.substr(1) : text;
        if (magnitude == "inf" || magnitude == "nan") {
            double v = magnitude == "inf" ? INFINITY : NAN;
            return module_->get_float(expected, negative ? -v : v);
        }
        if (expected->float_kind() == float_format::f32) {
            float v = 0;
            auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
            if (ec != std::errc{} || end != text.data() + text.size()) {
                error_at(t, "invalid float '" + t.text + "'");
                return nullptr;
            }
            return module_->get_float(expected, static_cast<double>(v));
        }
        double v = 0;
        auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
        if (ec != std::errc{} || end != text.data() + text.size()) {
            error_at(t, "invalid float '" + t.text + "'");
            return nullptr;
        }
        return module_->get_float(expected, v);
    }

    bool parse_initializer(pending_global& g) {
        pos_ = g.init_start;
        const type* t = g.var->value_type();
        initializer init;
        if (accept_word("zeroinit")) {
            init.which = initializer::kind::zero;
        } else if (at(token_kind::c_string)) {
            const token& s = advance();
            // The bytes of the whole value, padding included (any type of that size).
            u64 size = module_->layout().alloc_size(t);
            if (size != s.text.size()) {
                return error_at(s, "a byte string of length " + std::to_string(s.text.size()) +
                                       " cannot initialize " + t->to_string() + " (" +
                                       std::to_string(size) + " bytes)");
            }
            init.which = initializer::kind::bytes;
            init.bytes = module_->intern(s.text);
            if (accept_word("with")) {
                std::vector<pointer_fixup> pointers;
                if (!parse_pointer_fixups(pointers)) {
                    return false;
                }
                init.pointers = module_->memory().copy_array<pointer_fixup>(pointers);
            }
        } else {
            if (!t->is_scalar()) {
                return error("a " + t->to_string() + " global needs 'zeroinit' or a byte string");
            }
            value* c = parse_constant(t);
            if (c == nullptr) {
                return false;
            }
            init.which = initializer::kind::constant;
            init.constant = c;
        }
        g.var->set_initializer(init);
        return true;
    }

    /// [offset: @global, offset: @global + addend, ...] after a byte string.
    bool parse_pointer_fixups(std::vector<pointer_fixup>& out) {
        if (!expect(token_kind::lbracket)) {
            return false;
        }
        do {
            pointer_fixup p;
            const token& at = peek();
            std::optional<u64> offset = parse_count();
            if (!offset || !expect(token_kind::colon)) {
                return false;
            }
            p.offset = *offset;
            const token& name = peek();
            if (name.kind != token_kind::global) {
                return error_at(name, "expected '@name' for a pointer in the initializer");
            }
            p.target = module_->find_global(name.text);
            if (p.target == nullptr) {
                return error_at(name, "unknown global '@" + name.text + "'");
            }
            advance();
            if (accept(token_kind::plus)) {
                const token& n = peek();
                i64 addend = 0;
                auto [end, ec] =
                    std::from_chars(n.text.data(), n.text.data() + n.text.size(), addend);
                if (n.kind != token_kind::number || ec != std::errc{} ||
                    end != n.text.data() + n.text.size()) {
                    return error_at(n, "expected an integer addend");
                }
                advance();
                p.addend = addend;
            }
            (void)at;
            out.push_back(p);
        } while (accept(token_kind::comma));
        return expect(token_kind::rbracket);
    }

    // ---- Function bodies -----------------------------------------------------------------

    struct block_info {
        basic_block* block;
        usize token_index;
    };

    bool parse_body(pending_function& f) {
        fn_ = f.fn;
        locals_.clear();
        forward_.clear();
        blocks_.clear();
        for (usize i = 0; i < f.arg_names.size(); ++i) {
            argument* a = fn_->arg(i);
            if (f.arg_names[i].empty()) {
                return error_at(tokens_[f.body_start - 1],
                                "every parameter of a definition needs a name");
            }
            a->set_name(module_->intern(f.arg_names[i]));
            if (!define_local(f.arg_names[i], a, {file_, f.arg_offsets[i]})) {
                return false;
            }
        }
        if (!scan_blocks(f)) {
            return false;
        }
        if (blocks_.empty()) {
            return error_at(tokens_[f.body_start - 1], "a function body needs at least one block");
        }
        builder b(*module_);
        builder_ = &b;
        pos_ = f.body_start;
        basic_block* current = nullptr;
        while (pos_ < f.body_end) {
            if (!peek().line_start) {
                return error("expected a new line before the next statement");
            }
            auto label = labels_.find(peek().offset);
            if (label != labels_.end()) {
                current = label->second;
                if (!parse_label_line(current)) {
                    return false;
                }
                b.set_insert_point(current);
                continue;
            }
            if (current == nullptr) {
                return error("expected a block label before the first instruction");
            }
            if (!parse_instruction()) {
                return false;
            }
        }
        for (const auto& [name, placeholder] : forward_) {
            return error_at(tokens_[placeholder.token_index],
                            "'%" + name + "' is used but never defined");
        }
        builder_ = nullptr;
        return true;
    }

    /// Whether the "(" at tokens_[open] closes on the same line and is followed by ":".
    [[nodiscard]] bool label_with_params(usize open, usize end) const {
        for (usize i = open + 1; i < end && !tokens_[i].line_start; ++i) {
            if (tokens_[i].kind == token_kind::rparen) {
                return i + 1 < end && tokens_[i + 1].kind == token_kind::colon;
            }
        }
        return false;
    }

    /// Finds every label line and creates its block with typed parameters, so that branches
    /// to later blocks know the parameter types of their arguments.
    bool scan_blocks(pending_function& f) {
        labels_.clear();
        std::unordered_map<std::string, basic_block*> by_name;
        for (usize i = f.body_start; i < f.body_end; ++i) {
            const token& t = tokens_[i];
            if (!t.line_start ||
                (t.kind != token_kind::identifier && t.kind != token_kind::string)) {
                continue;
            }
            const token& after = tokens_[i + 1];
            if (after.kind != token_kind::colon && after.kind != token_kind::lparen) {
                continue;
            }
            if (t.kind == token_kind::identifier &&
                parse_opcode(t.text.substr(0, t.text.find('.')))) {
                // An opcode such as "call" followed by "(" is not a label, unless the
                // parenthesized list is followed by ":" (a label like "or.end(i1 %x):").
                if (after.kind != token_kind::colon && !label_with_params(i + 1, f.body_end)) {
                    continue;
                }
            }
            if (by_name.contains(t.text)) {
                return error_at(t, "block '" + t.text + "' is already defined");
            }
            basic_block* block = fn_->create_block(t.text);
            block->set_location(location(t));
            by_name.emplace(t.text, block);
            labels_.emplace(t.offset, block);
            if (after.kind == token_kind::lparen) {
                pos_ = i + 2;
                if (!at(token_kind::rparen)) {
                    do {
                        const type* param = parse_type();
                        if (param == nullptr) {
                            return false;
                        }
                        if (!param->is_first_class()) {
                            return error(
                                "block parameters must be integers, floats, pointers or vectors");
                        }
                        if (!at(token_kind::local)) {
                            return error("expected a parameter name");
                        }
                        block->add_param(param, advance().text);
                    } while (accept(token_kind::comma));
                }
                if (!expect(token_kind::rparen) || !expect(token_kind::colon)) {
                    return false;
                }
            }
        }
        blocks_ = std::move(by_name);
        return true;
    }

    bool parse_label_line(basic_block* block) {
        advance(); // label
        if (accept(token_kind::lparen)) {
            for (usize i = 0; i < block->params().size(); ++i) {
                parse_type(); // already parsed by scan_blocks
                const token& name = advance();
                if (!define_local(name.text, block->param(i), location(name))) {
                    return false;
                }
                accept(token_kind::comma);
            }
            expect(token_kind::rparen);
        }
        return expect(token_kind::colon);
    }

    struct forward_ref {
        instruction* placeholder;
        usize token_index;
    };

    bool define_local(const std::string& name, value* v, source_location where) {
        if (locals_.contains(name)) {
            diags_.error(where, "'%" + name + "' is already defined");
            failed_ = true;
            return false;
        }
        auto it = forward_.find(name);
        if (it != forward_.end()) {
            instruction* placeholder = it->second.placeholder;
            if (placeholder->ty() != v->ty()) {
                diags_.error(where, "'%" + name + "' is defined with type " + v->ty()->to_string() +
                                        " but used as " + placeholder->ty()->to_string());
                failed_ = true;
                return false;
            }
            placeholder->replace_all_uses_with(v);
            forward_.erase(it);
        }
        locals_.emplace(name, v);
        return true;
    }

    value* parse_value(const type* expected) {
        if (expected->is_void()) {
            error("a value cannot have type void");
            return nullptr;
        }
        if (!at(token_kind::local)) {
            return parse_constant(expected);
        }
        const token& t = advance();
        auto it = locals_.find(t.text);
        if (it != locals_.end()) {
            if (it->second->ty() != expected) {
                error_at(t, "'%" + t.text + "' has type " + it->second->ty()->to_string() +
                                ", but " + expected->to_string() + " is expected");
                return nullptr;
            }
            return it->second;
        }
        auto fwd = forward_.find(t.text);
        if (fwd != forward_.end()) {
            if (fwd->second.placeholder->ty() != expected) {
                error_at(t, "'%" + t.text + "' is used as both " +
                                fwd->second.placeholder->ty()->to_string() + " and " +
                                expected->to_string());
                return nullptr;
            }
            return fwd->second.placeholder;
        }
        instruction* placeholder = module_->create_instruction(opcode::unreachable, expected, 0, 0);
        forward_.emplace(t.text, forward_ref{placeholder, pos_ - 1});
        return placeholder;
    }

    value* parse_typed_value() {
        const type* t = parse_type();
        if (t == nullptr) {
            return nullptr;
        }
        return parse_value(t);
    }

    bool parse_target(jump_to& target, std::vector<value*>& storage) {
        const token& label = peek();
        if (label.kind != token_kind::identifier && label.kind != token_kind::string) {
            return error("expected a block label");
        }
        advance();
        auto it = blocks_.find(label.text);
        if (it == blocks_.end()) {
            return error_at(label, "unknown block '" + label.text + "'");
        }
        basic_block* block = it->second;
        usize first = storage.size();
        if (accept(token_kind::lparen)) {
            if (!at(token_kind::rparen)) {
                do {
                    usize index = storage.size() - first;
                    if (index >= block->params().size()) {
                        return error("too many arguments for block '" + label.text + "'");
                    }
                    value* arg = parse_value(block->param(index)->ty());
                    if (arg == nullptr) {
                        return false;
                    }
                    storage.push_back(arg);
                } while (accept(token_kind::comma));
            }
            if (!expect(token_kind::rparen)) {
                return false;
            }
        }
        if (storage.size() - first != block->params().size()) {
            return error_at(label, "block '" + label.text + "' takes " +
                                       std::to_string(block->params().size()) + " arguments, but " +
                                       std::to_string(storage.size() - first) + " were given");
        }
        target.block = block;
        target.args = {}; // filled in once storage stops growing
        return true;
    }

    bool parse_align(u64& align) {
        if (!accept(token_kind::comma)) {
            return true;
        }
        if (!expect_word("align")) {
            return false;
        }
        std::optional<u64> value = parse_count();
        if (!value) {
            return false;
        }
        if (*value == 0 || (*value & (*value - 1)) != 0) {
            return error("alignment must be a power of two");
        }
        align = *value;
        return true;
    }

    bool parse_instruction() {
        const token& start = peek();
        std::string result_name;
        u32 result_offset = 0;
        if (at(token_kind::local)) {
            result_offset = peek().offset;
            result_name = advance().text;
            if (!expect(token_kind::equals)) {
                return false;
            }
        }
        if (!at(token_kind::identifier)) {
            return error("expected an instruction");
        }
        const token& op_token = advance();
        std::vector<std::string_view> parts;
        std::string_view spelled = op_token.text;
        while (true) {
            usize dot = spelled.find('.');
            parts.push_back(spelled.substr(0, dot));
            if (dot == std::string_view::npos) {
                break;
            }
            spelled.remove_prefix(dot + 1);
        }
        std::optional<opcode> op = parse_opcode(parts[0]);
        if (!op) {
            return error_at(op_token, "unknown instruction '" + std::string(parts[0]) + "'");
        }
        usize flag_start = 1;
        u8 predicate = 0;
        if (*op == opcode::icmp || *op == opcode::fcmp) {
            if (parts.size() < 2) {
                return error_at(
                    op_token, "'" + std::string(parts[0]) + "' needs a predicate, like '" +
                                  std::string(parts[0]) + (*op == opcode::icmp ? ".eq'" : ".olt'"));
            }
            if (*op == opcode::icmp) {
                auto p = parse_int_predicate(parts[1]);
                if (!p) {
                    return error_at(op_token,
                                    "unknown integer predicate '" + std::string(parts[1]) + "'");
                }
                predicate = static_cast<u8>(*p);
            } else {
                auto p = parse_float_predicate(parts[1]);
                if (!p) {
                    return error_at(op_token,
                                    "unknown float predicate '" + std::string(parts[1]) + "'");
                }
                predicate = static_cast<u8>(*p);
            }
            flag_start = 2;
        }
        u16 flags = 0;
        for (usize i = flag_start; i < parts.size(); ++i) {
            u16 bit = 0;
            for (const flag_name& f : flag_names) {
                if (f.text == parts[i]) {
                    bit = f.bit;
                }
            }
            if (bit == 0) {
                return error_at(op_token, "unknown flag '" + std::string(parts[i]) + "'");
            }
            if ((allowed_flags(*op) & bit) == 0) {
                return error_at(op_token, "'" + std::string(parts[i]) + "' is not allowed on '" +
                                              std::string(parts[0]) + "'");
            }
            flags |= bit;
        }

        builder_->set_location(location(start));
        instruction* inst = parse_operands(*op, flags, predicate);
        if (inst == nullptr) {
            return false;
        }
        if (!at_statement_end()) {
            return error("expected the end of the instruction");
        }
        if (!result_name.empty()) {
            if (inst->ty()->is_void()) {
                return error_at(start, "'" + std::string(parts[0]) + "' produces no value to name");
            }
            inst->set_name(module_->intern(result_name));
            if (!define_local(result_name, inst, {file_, result_offset})) {
                return false;
            }
        }
        return true;
    }

    instruction* parse_operands(opcode op, u16 flags, u8 predicate) {
        builder& b = *builder_;
        type_table& types = module_->types();
        switch (category(op)) {
        case opcode_category::int_binary:
        case opcode_category::float_binary: {
            value* lhs = parse_typed_value();
            if (lhs == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* rhs = parse_value(lhs->ty());
            return rhs == nullptr ? nullptr : b.binary(op, lhs, rhs, flags);
        }
        case opcode_category::float_unary: {
            value* v = parse_typed_value();
            return v == nullptr ? nullptr : b.fneg(v, flags);
        }
        case opcode_category::freeze: {
            value* v = parse_typed_value();
            return v == nullptr ? nullptr : b.freeze(v);
        }
        case opcode_category::int_compare:
        case opcode_category::float_compare: {
            value* lhs = parse_typed_value();
            if (lhs == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* rhs = parse_value(lhs->ty());
            if (rhs == nullptr) {
                return nullptr;
            }
            if (op == opcode::icmp) {
                return b.icmp(static_cast<int_predicate>(predicate), lhs, rhs);
            }
            return b.fcmp(static_cast<float_predicate>(predicate), lhs, rhs, flags);
        }
        case opcode_category::cast: {
            value* v = parse_typed_value();
            if (v == nullptr || !expect_word("to")) {
                return nullptr;
            }
            const type* to = parse_type();
            return to == nullptr ? nullptr : b.cast(op, v, to);
        }
        case opcode_category::select: {
            value* condition = parse_typed_value();
            if (condition == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* if_true = parse_typed_value();
            if (if_true == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* if_false = parse_value(if_true->ty());
            return if_false == nullptr ? nullptr : b.select(condition, if_true, if_false);
        }
        case opcode_category::vector: {
            value* v = parse_typed_value();
            if (v == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            if (!v->ty()->is_vector()) {
                error("'" + std::string(opcode_name(op)) + "' needs a vector, not " +
                      v->ty()->to_string());
                return nullptr;
            }
            if (op == opcode::extractelement) {
                value* index = parse_typed_value();
                return index == nullptr ? nullptr : b.extract_element(v, index);
            }
            if (op == opcode::insertelement) {
                value* element = parse_typed_value();
                if (element == nullptr || !expect(token_kind::comma)) {
                    return nullptr;
                }
                value* index = parse_typed_value();
                return index == nullptr ? nullptr : b.insert_element(v, element, index);
            }
            value* second = parse_value(v->ty());
            if (second == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* mask = parse_typed_value();
            if (mask == nullptr) {
                return nullptr;
            }
            if (!mask->ty()->is_vector()) {
                error("the shuffle mask must be a vector of i32");
                return nullptr;
            }
            return b.shuffle_vector(v, second, mask);
        }
        case opcode_category::memory:
            return parse_memory(op, flags);
        case opcode_category::call:
            return parse_call(flags);
        case opcode_category::terminator:
            return parse_terminator(op);
        }
        (void)types;
        return nullptr;
    }

    instruction* parse_memory(opcode op, u16 flags) {
        builder& b = *builder_;
        type_table& types = module_->types();
        u64 align = 0;
        switch (op) {
        case opcode::alloca: {
            const type* t = parse_type();
            if (t == nullptr || !parse_align(align)) {
                return nullptr;
            }
            if (!t->is_sized()) {
                error("cannot allocate an unsized type");
                return nullptr;
            }
            return b.alloca_(t, align);
        }
        case opcode::load: {
            const type* t = parse_type();
            if (t == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* pointer = parse_value(types.ptr());
            if (pointer == nullptr || !parse_align(align)) {
                return nullptr;
            }
            return b.load(t, pointer, align, flags);
        }
        case opcode::store: {
            value* v = parse_typed_value();
            if (v == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* pointer = parse_value(types.ptr());
            if (pointer == nullptr || !parse_align(align)) {
                return nullptr;
            }
            return b.store(v, pointer, align, flags);
        }
        case opcode::ptradd: {
            value* pointer = parse_value(types.ptr());
            if (pointer == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            value* offset = parse_typed_value();
            return offset == nullptr ? nullptr : b.ptradd(pointer, offset, flags);
        }
        default:
            ALPINE_UNREACHABLE("not a memory opcode");
        }
    }

    instruction* parse_call(u16 flags) {
        type_table& types = module_->types();
        const type* result = parse_type();
        if (result == nullptr) {
            return nullptr;
        }
        value* callee = nullptr;
        if (at(token_kind::global)) {
            const token& name = advance();
            callee = module_->find_global(name.text);
            if (callee == nullptr) {
                error_at(name, "unknown function '@" + name.text + "'");
                return nullptr;
            }
        } else {
            callee = parse_value(types.ptr());
            if (callee == nullptr) {
                return nullptr;
            }
        }
        if (!expect(token_kind::lparen)) {
            return nullptr;
        }
        std::vector<value*> args;
        std::vector<const type*> arg_types;
        if (!at(token_kind::rparen)) {
            do {
                value* arg = parse_typed_value();
                if (arg == nullptr) {
                    return nullptr;
                }
                args.push_back(arg);
                arg_types.push_back(arg->ty());
            } while (accept(token_kind::comma));
        }
        if (!expect(token_kind::rparen)) {
            return nullptr;
        }
        // A call to a known function with exactly its parameters uses that function's signature;
        // otherwise the call site describes its own (non-variadic) signature.
        const type* signature = types.function(result, arg_types, false);
        if (callee->kind() == value_kind::function) {
            const type* declared = static_cast<function*>(callee)->signature();
            if (declared->return_type() == result && !declared->is_variadic() &&
                std::ranges::equal(declared->params(), arg_types)) {
                signature = declared;
            }
        }
        return builder_->call(signature, callee, args, flags);
    }

    instruction* parse_terminator(opcode op) {
        builder& b = *builder_;
        std::vector<value*> storage;
        switch (op) {
        case opcode::ret: {
            const type* result = fn_->return_type();
            if (at_statement_end()) {
                return b.ret();
            }
            if (result->is_void()) {
                error("this function returns void, so 'ret' takes no value");
                return nullptr;
            }
            value* v = parse_value(result);
            return v == nullptr ? nullptr : b.ret(v);
        }
        case opcode::jmp: {
            jump_to target{nullptr};
            if (!parse_target(target, storage)) {
                return nullptr;
            }
            target.args = storage;
            return b.jmp(target);
        }
        case opcode::br: {
            value* condition = parse_value(module_->types().i1());
            if (condition == nullptr || !expect(token_kind::comma)) {
                return nullptr;
            }
            jump_to if_true{nullptr};
            jump_to if_false{nullptr};
            if (!parse_target(if_true, storage)) {
                return nullptr;
            }
            usize split = storage.size();
            if (!expect(token_kind::comma) || !parse_target(if_false, storage)) {
                return nullptr;
            }
            if_true.args = std::span<value* const>(storage).subspan(0, split);
            if_false.args = std::span<value* const>(storage).subspan(split);
            return b.br(condition, if_true, if_false);
        }
        case opcode::switch_:
            return parse_switch();
        case opcode::unreachable:
            return b.unreachable();
        case opcode::trap:
            return b.trap();
        default:
            ALPINE_UNREACHABLE("not a terminator");
        }
    }

    instruction* parse_switch() {
        value* v = parse_typed_value();
        if (v == nullptr) {
            return nullptr;
        }
        if (!v->ty()->is_integer()) {
            error("'switch' needs an integer value");
            return nullptr;
        }
        if (!expect(token_kind::comma)) {
            return nullptr;
        }
        std::vector<value*> storage;
        std::vector<usize> splits;
        jump_to default_target{nullptr};
        if (!parse_target(default_target, storage)) {
            return nullptr;
        }
        splits.push_back(storage.size());
        std::vector<switch_case> cases;
        if (!expect(token_kind::lbracket)) {
            return nullptr;
        }
        if (!at(token_kind::rbracket)) {
            do {
                const token& case_token = peek();
                value* c = parse_constant(v->ty());
                if (c == nullptr || !expect(token_kind::colon)) {
                    return nullptr;
                }
                const apint& case_value = static_cast<constant_int*>(c)->get();
                for (const switch_case& existing : cases) {
                    if (existing.value == case_value) {
                        error_at(case_token,
                                 "duplicate case value " + case_value.to_string(10, true));
                        return nullptr;
                    }
                }
                jump_to target{nullptr};
                if (!parse_target(target, storage)) {
                    return nullptr;
                }
                splits.push_back(storage.size());
                cases.push_back({case_value, target});
            } while (accept(token_kind::comma));
        }
        if (!expect(token_kind::rbracket)) {
            return nullptr;
        }
        std::span<value* const> all(storage);
        default_target.args = all.subspan(0, splits[0]);
        for (usize i = 0; i < cases.size(); ++i) {
            cases[i].target.args = all.subspan(splits[i], splits[i + 1] - splits[i]);
        }
        return builder_->switch_(v, default_target, cases);
    }

    alpine::context& ctx_;
    u32 file_;
    diagnostic_engine& diags_;
    std::string_view text_;
    std::vector<token> tokens_;
    usize pos_ = 0;
    bool failed_ = false;
    std::unique_ptr<module> module_;
    std::vector<pending_global> globals_;
    std::vector<pending_function> functions_;

    function* fn_ = nullptr;
    builder* builder_ = nullptr;
    std::unordered_map<std::string, value*> locals_;
    std::unordered_map<std::string, forward_ref> forward_;
    std::unordered_map<std::string, basic_block*> blocks_;
    std::unordered_map<u32, basic_block*> labels_;
};

} // namespace

std::unique_ptr<module> parse(alpine::context& ctx, const source_manager& sources, u32 file,
                              diagnostic_engine& diags) {
    return parser(ctx, sources, file, diags).run();
}

} // namespace alpine::lil
