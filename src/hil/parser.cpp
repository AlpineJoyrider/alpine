#include "alpine/hil/parser.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace alpine::hil {

namespace {

enum class token_kind : u8 {
    end,
    identifier,
    integer,
    floating,
    character,
    string,
    intrinsic,
    punct
};

struct token {
    token_kind kind = token_kind::end;
    std::string_view text; ///< The source text; for punctuation, the operator itself.
    source_location location;
};

constexpr std::array<std::string_view, 52> punctuators = {
    "...", "<<=", ">>=", "+%=", "-%=", "*%=", "+%", "-%", "*%", "->", "..", "<<", ">>",
    "<=",  ">=",  "==",  "!=",  "&&",  "||",  "+=", "-=", "*=", "/=", "%=", "&=", "|=",
    "~=",  "(",   ")",   "{",   "}",   "[",   "]",  ",",  ";",  ":",  ".",  "^",  "?",
    "=",   "<",   ">",   "+",   "-",   "*",   "/",  "%",  "&",  "|",  "~",  "!",  "@"};

constexpr std::array<std::string_view, 17> keywords = {
    "struct", "union", "enum",     "extern", "export", "const", "if",    "else", "while",
    "for",    "break", "continue", "return", "as",     "true",  "false", "null"};

bool is_identifier_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool is_digit(char c) {
    return c >= '0' && c <= '9';
}
bool is_identifier_char(char c) {
    return is_identifier_start(c) || is_digit(c);
}

/// Splits the source into tokens. Comments are // to the end of the line and /* ... */.
class lexer {
public:
    lexer(std::string_view text, u32 file, diagnostic_engine& diags)
        : text_(text), file_(file), diags_(diags) {}

    bool run(std::vector<token>& out) {
        while (true) {
            if (!skip_space()) {
                return false;
            }
            if (pos_ >= text_.size()) {
                out.push_back({token_kind::end, {}, here()});
                return true;
            }
            auto t = next();
            if (!t) {
                return false;
            }
            out.push_back(*t);
        }
    }

private:
    [[nodiscard]] source_location here() const { return {file_, static_cast<u32>(pos_)}; }
    [[nodiscard]] char peek(usize ahead = 0) const {
        return pos_ + ahead < text_.size() ? text_[pos_ + ahead] : '\0';
    }

    bool error(usize at, std::string message) {
        diags_.error({file_, static_cast<u32>(at)}, std::move(message));
        return false;
    }

    bool skip_space() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else if (c == '/' && peek(1) == '/') {
                while (pos_ < text_.size() && text_[pos_] != '\n') {
                    ++pos_;
                }
            } else if (c == '/' && peek(1) == '*') {
                usize start = pos_;
                usize end = text_.find("*/", pos_ + 2);
                if (end == std::string_view::npos) {
                    return error(start, "unterminated comment");
                }
                pos_ = end + 2;
            } else {
                break;
            }
        }
        return true;
    }

    std::optional<token> next() {
        usize start = pos_;
        char c = text_[pos_];
        auto make = [&](token_kind kind) {
            return token{kind, text_.substr(start, pos_ - start), {file_, static_cast<u32>(start)}};
        };
        if (is_identifier_start(c)) {
            while (is_identifier_char(peek())) {
                ++pos_;
            }
            return make(token_kind::identifier);
        }
        if (c == '@' && is_identifier_start(peek(1))) {
            ++pos_;
            while (is_identifier_char(peek())) {
                ++pos_;
            }
            return make(token_kind::intrinsic);
        }
        if (is_digit(c)) {
            return number();
        }
        if (c == '\'' || c == '"') {
            char quote = c;
            ++pos_;
            while (pos_ < text_.size() && text_[pos_] != quote && text_[pos_] != '\n') {
                pos_ += text_[pos_] == '\\' ? 2 : 1;
            }
            if (pos_ >= text_.size() || text_[pos_] != quote) {
                error(start, quote == '"' ? "unterminated string literal"
                                          : "unterminated character literal");
                return std::nullopt;
            }
            ++pos_;
            return make(quote == '"' ? token_kind::string : token_kind::character);
        }
        for (std::string_view p : punctuators) {
            if (text_.substr(pos_).starts_with(p)) {
                pos_ += p.size();
                return make(token_kind::punct);
            }
        }
        error(start, std::string("unexpected character '") + c + "'");
        return std::nullopt;
    }

    std::optional<token> number() {
        usize start = pos_;
        bool is_float = false;
        if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'b' || peek(1) == 'o')) {
            pos_ += 2;
            while (is_identifier_char(peek())) {
                ++pos_;
            }
        } else {
            while (is_digit(peek()) || peek() == '_') {
                ++pos_;
            }
            if (peek() == '.' && is_digit(peek(1))) {
                is_float = true;
                ++pos_;
                while (is_digit(peek()) || peek() == '_') {
                    ++pos_;
                }
            }
            if (peek() == 'e' || peek() == 'E') {
                usize save = pos_;
                ++pos_;
                if (peek() == '+' || peek() == '-') {
                    ++pos_;
                }
                if (is_digit(peek())) {
                    is_float = true;
                    while (is_digit(peek())) {
                        ++pos_;
                    }
                } else {
                    pos_ = save;
                }
            }
            if (is_identifier_char(peek())) {
                error(pos_, "unexpected character after a number");
                return std::nullopt;
            }
        }
        return token{is_float ? token_kind::floating : token_kind::integer,
                     text_.substr(start, pos_ - start),
                     {file_, static_cast<u32>(start)}};
    }

    std::string_view text_;
    u32 file_;
    diagnostic_engine& diags_;
    usize pos_ = 0;
};

/// Binary operator precedence; higher binds tighter. 0: not a binary operator.
int precedence(std::string_view op) {
    if (op == "||") {
        return 1;
    }
    if (op == "&&") {
        return 2;
    }
    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
        return 3;
    }
    if (op == "+" || op == "-" || op == "|" || op == "~" || op == "+%" || op == "-%") {
        return 4;
    }
    if (op == "*" || op == "*%" || op == "/" || op == "%" || op == "<<" || op == ">>" ||
        op == "&") {
        return 5;
    }
    return 0;
}

binary_op binary_op_of(std::string_view op) {
    static constexpr std::pair<std::string_view, binary_op> table[] = {
        {"+", binary_op::add},       {"-", binary_op::sub},          {"*", binary_op::mul},
        {"+%", binary_op::add_wrap}, {"-%", binary_op::sub_wrap},    {"*%", binary_op::mul_wrap},
        {"/", binary_op::div},       {"%", binary_op::rem},          {"<<", binary_op::shl},
        {">>", binary_op::shr},      {"&", binary_op::bit_and},      {"|", binary_op::bit_or},
        {"~", binary_op::bit_xor},   {"==", binary_op::eq},          {"!=", binary_op::ne},
        {"<", binary_op::lt},        {"<=", binary_op::le},          {">", binary_op::gt},
        {">=", binary_op::ge},       {"&&", binary_op::logical_and}, {"||", binary_op::logical_or},
    };
    for (auto [text, op_value] : table) {
        if (text == op) {
            return op_value;
        }
    }
    ALPINE_UNREACHABLE("not a binary operator");
}

class parser {
public:
    parser(module& m, std::vector<token> tokens, diagnostic_engine& diags)
        : m_(m), tokens_(std::move(tokens)), diags_(diags) {}

    bool parse_module() {
        while (!at_end()) {
            if (!parse_top_level()) {
                return false;
            }
        }
        return true;
    }

private:
    // -- Token helpers ------------------------------------------------------------------------

    [[nodiscard]] const token& peek(usize ahead = 0) const {
        usize i = std::min(pos_ + ahead, tokens_.size() - 1);
        return tokens_[i];
    }
    [[nodiscard]] bool at_end() const { return peek().kind == token_kind::end; }
    [[nodiscard]] bool is_punct(std::string_view p, usize ahead = 0) const {
        return peek(ahead).kind == token_kind::punct && peek(ahead).text == p;
    }
    [[nodiscard]] bool is_word(std::string_view w, usize ahead = 0) const {
        return peek(ahead).kind == token_kind::identifier && peek(ahead).text == w;
    }
    const token& advance() {
        const token& t = tokens_[pos_];
        if (pos_ + 1 < tokens_.size()) {
            ++pos_;
        }
        return t;
    }
    bool accept_punct(std::string_view p) {
        if (is_punct(p)) {
            advance();
            return true;
        }
        return false;
    }
    bool accept_word(std::string_view w) {
        if (is_word(w)) {
            advance();
            return true;
        }
        return false;
    }

    bool error(source_location at, std::string message) {
        diags_.error(at, std::move(message));
        return false;
    }
    [[nodiscard]] std::string describe(const token& t) const {
        switch (t.kind) {
        case token_kind::end:
            return "the end of the file";
        case token_kind::identifier:
            return "'" + std::string(t.text) + "'";
        default:
            return "'" + std::string(t.text) + "'";
        }
    }
    bool expect_punct(std::string_view p) {
        if (accept_punct(p)) {
            return true;
        }
        return error(peek().location,
                     "expected '" + std::string(p) + "', found " + describe(peek()));
    }
    std::optional<token> expect_name(std::string_view what) {
        const token& t = peek();
        if (t.kind != token_kind::identifier || is_keyword(t.text) ||
            is_primitive_type_name(t.text)) {
            error(t.location, "expected " + std::string(what) + ", found " + describe(t));
            return std::nullopt;
        }
        return advance();
    }

    // -- Declarations -------------------------------------------------------------------------

    bool parse_top_level() {
        source_location start = peek().location;
        if (accept_word("struct")) {
            return parse_struct(start, false);
        }
        // 'packed' is not reserved: it only has a meaning before 'struct'.
        if (is_word("packed") && is_word("struct", 1)) {
            advance();
            advance();
            return parse_struct(start, false, true);
        }
        if (accept_word("union")) {
            return parse_struct(start, true);
        }
        if (accept_word("enum")) {
            return parse_enum();
        }
        bool is_export = false;
        bool is_extern = false;
        if (accept_word("export")) {
            is_export = true;
        } else if (accept_word("extern")) {
            is_extern = true;
        }
        bool is_const = accept_word("const");
        type_expr* t = parse_type();
        if (t == nullptr) {
            return false;
        }
        auto name = expect_name("a name");
        if (!name) {
            return false;
        }
        if (is_punct("(")) {
            if (is_const) {
                return error(start, "functions cannot be 'const'");
            }
            return parse_function(*name, t, is_export, is_extern);
        }
        auto* v = m_.make<variable_decl>(name->location, name->text, variable_kind::global);
        v->type_syntax = t;
        v->is_const = is_const;
        v->is_export = is_export;
        v->is_extern = is_extern;
        if (accept_punct("=")) {
            if (is_extern) {
                return error(peek().location, "an extern global cannot have an initializer");
            }
            v->init = parse_expr();
            if (v->init == nullptr) {
                return false;
            }
        }
        if (!expect_punct(";")) {
            return false;
        }
        m_.decls.push_back(v);
        return true;
    }

    bool parse_struct(source_location start, bool is_union, bool is_packed = false) {
        auto name = expect_name(is_union ? "a union name" : "a struct name");
        if (!name) {
            return false;
        }
        (void)start;
        auto* s = m_.make<struct_decl>(name->location, name->text);
        s->is_union = is_union;
        s->is_packed = is_packed;
        if (!expect_punct("{")) {
            return false;
        }
        if ((is_union || is_packed) && is_punct("}")) {
            return error(peek().location, is_union ? "a union needs at least one field"
                                                   : "a packed struct needs at least one field");
        }
        while (!accept_punct("}")) {
            type_expr* t = parse_type();
            if (t == nullptr) {
                return false;
            }
            auto field = expect_name("a field name");
            if (!field || !expect_punct(";")) {
                return false;
            }
            s->fields.push_back({field->text, field->location, t, nullptr});
        }
        m_.decls.push_back(s);
        return true;
    }

    bool parse_enum() {
        auto name = expect_name("an enum name");
        if (!name) {
            return false;
        }
        auto* e = m_.make<enum_decl>(name->location, name->text);
        if (accept_punct(":")) {
            e->backing_syntax = parse_type();
            if (e->backing_syntax == nullptr) {
                return false;
            }
        }
        if (!expect_punct("{")) {
            return false;
        }
        while (!accept_punct("}")) {
            auto member = expect_name("an enum member name");
            if (!member) {
                return false;
            }
            enum_member m;
            m.name = member->text;
            m.location = member->location;
            if (accept_punct("=")) {
                m.value = parse_expr();
                if (m.value == nullptr) {
                    return false;
                }
            }
            e->members.push_back(m);
            if (!accept_punct(",")) {
                if (!expect_punct("}")) {
                    return false;
                }
                break;
            }
        }
        if (e->members.empty()) {
            return error(e->location, "an enum needs at least one member");
        }
        m_.decls.push_back(e);
        return true;
    }

    bool parse_function(const token& name, type_expr* return_type, bool is_export, bool is_extern) {
        auto* f = m_.make<function_decl>(name.location, name.text);
        f->return_syntax = return_type;
        f->is_export = is_export;
        f->is_extern = is_extern;
        expect_punct("(");
        if (!is_punct(")")) {
            do {
                if (accept_punct("...")) {
                    f->is_variadic = true;
                    break; // must be last
                }
                type_expr* t = parse_type();
                if (t == nullptr) {
                    return false;
                }
                std::string_view param_name;
                source_location location = t->location;
                if (!is_punct(",") && !is_punct(")")) {
                    auto n = expect_name("a parameter name");
                    if (!n) {
                        return false;
                    }
                    param_name = n->text;
                    location = n->location;
                } else if (!is_extern) {
                    return error(peek().location,
                                 "parameters of a function with a body need names");
                }
                auto* p = m_.make<variable_decl>(location, param_name, variable_kind::param);
                p->type_syntax = t;
                f->params.push_back(p);
            } while (accept_punct(","));
        }
        if (!expect_punct(")")) {
            return false;
        }
        if (is_extern) {
            if (!expect_punct(";")) {
                return false;
            }
        } else {
            if (!is_punct("{")) {
                return error(
                    peek().location,
                    "expected a function body; declare functions without one with 'extern'");
            }
            f->body = parse_block();
            if (f->body == nullptr) {
                return false;
            }
        }
        m_.decls.push_back(f);
        return true;
    }

    // -- Types --------------------------------------------------------------------------------

    /// True if the tokens at the current position start a type.
    [[nodiscard]] bool starts_type() const {
        if (is_punct("^") || is_punct("?") || is_punct("[") || is_punct("<")) {
            return true;
        }
        const token& t = peek();
        return t.kind == token_kind::identifier && is_primitive_type_name(t.text);
    }

    type_expr* parse_type() {
        const token& t = peek();
        auto* result = m_.make<type_expr>();
        result->location = t.location;
        if (is_punct("?")) {
            advance();
            if (!is_punct("^")) {
                error(peek().location, "expected '^' after '?': nullable pointers are written ?^T");
                return nullptr;
            }
            result->nullable = true;
        }
        if (accept_punct("^")) {
            result->kind = type_expr_kind::pointer;
            result->is_const = accept_word("const");
            if (is_word("fun")) {
                result->element = parse_function_type();
            } else {
                result->element = parse_type();
            }
            return result->element == nullptr ? nullptr : result;
        }
        if (accept_punct("[")) {
            if (accept_punct("]")) {
                result->kind = type_expr_kind::slice;
                result->is_const = accept_word("const");
                result->element = parse_type();
                return result->element == nullptr ? nullptr : result;
            }
            result->kind = type_expr_kind::array;
            const token& n = peek();
            if (n.kind != token_kind::integer) {
                error(n.location, "expected an array length, found " + describe(n));
                return nullptr;
            }
            advance();
            auto count = parse_u64(n.text);
            if (!count) {
                error(n.location, "invalid array length");
                return nullptr;
            }
            result->count = *count;
            if (!expect_punct("]")) {
                return nullptr;
            }
            result->element = parse_type();
            return result->element == nullptr ? nullptr : result;
        }
        if (accept_punct("<")) {
            result->kind = type_expr_kind::vector;
            const token& n = peek();
            if (n.kind != token_kind::integer) {
                error(n.location, "expected a lane count, found " + describe(n));
                return nullptr;
            }
            advance();
            auto count = parse_u64(n.text);
            if (!count) {
                error(n.location, "invalid lane count");
                return nullptr;
            }
            result->count = *count;
            if (!expect_punct(">")) {
                return nullptr;
            }
            result->element = parse_type();
            return result->element == nullptr ? nullptr : result;
        }
        if (is_word("fun")) {
            error(t.location,
                  "a function type can only be used behind a pointer, as in ^fun(i32) -> i32");
            return nullptr;
        }
        if (t.kind != token_kind::identifier || is_keyword(t.text)) {
            error(t.location, "expected a type, found " + describe(t));
            return nullptr;
        }
        advance();
        result->kind = type_expr_kind::named;
        result->name = t.text;
        return result;
    }

    type_expr* parse_function_type() {
        auto* f = m_.make<type_expr>();
        f->kind = type_expr_kind::function;
        f->location = advance().location; // fun
        if (!expect_punct("(")) {
            return nullptr;
        }
        if (!is_punct(")")) {
            do {
                if (accept_punct("...")) {
                    f->variadic = true;
                    break; // must be last
                }
                type_expr* p = parse_type();
                if (p == nullptr) {
                    return nullptr;
                }
                f->params.push_back(p);
            } while (accept_punct(","));
        }
        if (!expect_punct(")")) {
            return nullptr;
        }
        if (accept_punct("->")) {
            f->element = parse_type();
            if (f->element == nullptr) {
                return nullptr;
            }
        }
        return f;
    }

    static std::optional<u64> parse_u64(std::string_view text) {
        auto v = parse_integer_text(text);
        if (!v || !v->fits_u64()) {
            return std::nullopt;
        }
        return v->low_u64();
    }

public:
    /// Parses a decimal, 0x, 0b or 0o integer with optional '_' separators.
    static std::optional<apint> parse_integer_text(std::string_view text) {
        unsigned radix = 10;
        if (text.size() > 2 && text[0] == '0' &&
            (text[1] == 'x' || text[1] == 'b' || text[1] == 'o')) {
            radix = text[1] == 'x' ? 16 : text[1] == 'b' ? 2 : 8;
            text.remove_prefix(2);
        }
        std::string digits;
        for (char c : text) {
            if (c != '_') {
                digits += c;
            }
        }
        if (digits.empty() || digits.front() == '-') {
            return std::nullopt;
        }
        auto v = apint::parse(digits, 65535, radix);
        if (!v) {
            return std::nullopt;
        }
        u32 bits = std::max<u32>(v->active_bits(), 1);
        return v->trunc(bits);
    }

private:
    // -- Statements ---------------------------------------------------------------------------

    block_stmt* parse_block() {
        auto* b = m_.make<block_stmt>(peek().location);
        if (!expect_punct("{")) {
            return nullptr;
        }
        while (!accept_punct("}")) {
            if (at_end()) {
                error(peek().location, "expected '}', found the end of the file");
                return nullptr;
            }
            stmt* s = parse_stmt();
            if (s == nullptr) {
                return nullptr;
            }
            b->stmts.push_back(s);
        }
        return b;
    }

    /// True if the statement at the current position declares a variable.
    [[nodiscard]] bool starts_declaration() const {
        if (is_word("const") || starts_type()) {
            return true;
        }
        // Name Name: a variable of a struct type.
        const token& a = peek();
        const token& b = peek(1);
        return a.kind == token_kind::identifier && !is_keyword(a.text) &&
               b.kind == token_kind::identifier && !is_keyword(b.text);
    }

    stmt* parse_stmt() {
        const token& t = peek();
        source_location start = t.location;
        if (is_punct("{")) {
            return parse_block();
        }
        if (accept_word("if")) {
            if (!expect_punct("(")) {
                return nullptr;
            }
            expr* c = parse_expr();
            if (c == nullptr || !expect_punct(")")) {
                return nullptr;
            }
            stmt* then_branch = parse_stmt();
            if (then_branch == nullptr) {
                return nullptr;
            }
            stmt* else_branch = nullptr;
            if (accept_word("else")) {
                else_branch = parse_stmt();
                if (else_branch == nullptr) {
                    return nullptr;
                }
            }
            return m_.make<if_stmt>(start, c, then_branch, else_branch);
        }
        if (accept_word("while")) {
            if (!expect_punct("(")) {
                return nullptr;
            }
            expr* c = parse_expr();
            if (c == nullptr || !expect_punct(")")) {
                return nullptr;
            }
            stmt* body = parse_stmt();
            return body == nullptr ? nullptr : m_.make<while_stmt>(start, c, body);
        }
        if (accept_word("for")) {
            auto* f = m_.make<for_stmt>(start);
            if (!expect_punct("(")) {
                return nullptr;
            }
            if (!is_punct(";")) {
                f->init = parse_simple_stmt();
                if (f->init == nullptr) {
                    return nullptr;
                }
            }
            if (!expect_punct(";")) {
                return nullptr;
            }
            if (!is_punct(";")) {
                f->condition = parse_expr();
                if (f->condition == nullptr) {
                    return nullptr;
                }
            }
            if (!expect_punct(";")) {
                return nullptr;
            }
            if (!is_punct(")")) {
                f->step = parse_simple_stmt();
                if (f->step == nullptr) {
                    return nullptr;
                }
                if (f->step->kind == stmt_kind::declaration) {
                    error(f->step->location, "the step of a for loop cannot declare a variable");
                    return nullptr;
                }
            }
            if (!expect_punct(")")) {
                return nullptr;
            }
            f->body = parse_stmt();
            return f->body == nullptr ? nullptr : f;
        }
        if (accept_word("break")) {
            return expect_punct(";") ? m_.make<break_stmt>(start) : nullptr;
        }
        if (accept_word("continue")) {
            return expect_punct(";") ? m_.make<continue_stmt>(start) : nullptr;
        }
        if (accept_word("return")) {
            expr* v = nullptr;
            if (!is_punct(";")) {
                v = parse_expr();
                if (v == nullptr) {
                    return nullptr;
                }
            }
            return expect_punct(";") ? m_.make<return_stmt>(start, v) : nullptr;
        }
        stmt* s = parse_simple_stmt();
        if (s == nullptr || !expect_punct(";")) {
            return nullptr;
        }
        return s;
    }

    /// A declaration, an assignment or an expression, without the ';'.
    stmt* parse_simple_stmt() {
        source_location start = peek().location;
        if (starts_declaration()) {
            bool is_const = accept_word("const");
            type_expr* t = parse_type();
            if (t == nullptr) {
                return nullptr;
            }
            auto name = expect_name("a variable name");
            if (!name) {
                return nullptr;
            }
            auto* v = m_.make<variable_decl>(name->location, name->text, variable_kind::local);
            v->type_syntax = t;
            v->is_const = is_const;
            if (accept_punct("=")) {
                v->init = parse_expr();
                if (v->init == nullptr) {
                    return nullptr;
                }
            }
            return m_.make<declaration_stmt>(start, v);
        }
        expr* e = parse_expr();
        if (e == nullptr) {
            return nullptr;
        }
        static constexpr std::pair<std::string_view, binary_op> compound[] = {
            {"+=", binary_op::add},       {"-=", binary_op::sub},
            {"*=", binary_op::mul},       {"+%=", binary_op::add_wrap},
            {"-%=", binary_op::sub_wrap}, {"*%=", binary_op::mul_wrap},
            {"/=", binary_op::div},       {"%=", binary_op::rem},
            {"<<=", binary_op::shl},      {">>=", binary_op::shr},
            {"&=", binary_op::bit_and},   {"|=", binary_op::bit_or},
            {"~=", binary_op::bit_xor},
        };
        if (is_punct("=")) {
            source_location at = advance().location;
            expr* v = parse_expr();
            return v == nullptr ? nullptr : m_.make<assign_stmt>(at, e, v);
        }
        for (auto [text, op] : compound) {
            if (is_punct(text)) {
                source_location at = advance().location;
                expr* v = parse_expr();
                if (v == nullptr) {
                    return nullptr;
                }
                auto* a = m_.make<assign_stmt>(at, e, v);
                a->compound = true;
                a->op = op;
                return a;
            }
        }
        return m_.make<expression_stmt>(start, e);
    }

    // -- Expressions --------------------------------------------------------------------------

    expr* parse_expr(int min_precedence = 1) {
        expr* lhs = parse_cast();
        if (lhs == nullptr) {
            return nullptr;
        }
        while (true) {
            const token& t = peek();
            int p = t.kind == token_kind::punct ? precedence(t.text) : 0;
            if (p < min_precedence || p == 0) {
                return lhs;
            }
            source_location at = advance().location;
            binary_op op = binary_op_of(t.text);
            expr* rhs = parse_expr(p + 1);
            if (rhs == nullptr) {
                return nullptr;
            }
            if (is_comparison(op) && peek().kind == token_kind::punct &&
                precedence(peek().text) == 3) {
                error(peek().location, "comparisons cannot be chained; use && to combine them");
                return nullptr;
            }
            lhs = m_.make<binary_expr>(at, op, lhs, rhs);
        }
    }

    /// A unary expression followed by any number of 'as T' casts.
    expr* parse_cast() {
        expr* e = parse_unary();
        while (e != nullptr && is_word("as")) {
            source_location at = advance().location;
            type_expr* t = parse_type();
            if (t == nullptr) {
                return nullptr;
            }
            e = m_.make<cast_expr>(at, e, t);
        }
        return e;
    }

    expr* parse_unary() {
        const token& t = peek();
        if (t.kind == token_kind::punct) {
            std::optional<unary_op> op;
            if (t.text == "-") {
                op = unary_op::neg;
            } else if (t.text == "~") {
                op = unary_op::bit_not;
            } else if (t.text == "!") {
                op = unary_op::logical_not;
            } else if (t.text == "&") {
                op = unary_op::address_of;
            }
            if (op) {
                source_location at = advance().location;
                expr* operand = parse_unary();
                return operand == nullptr ? nullptr : m_.make<unary_expr>(at, *op, operand);
            }
        }
        return parse_postfix();
    }

    expr* parse_postfix() {
        expr* e = parse_primary();
        while (e != nullptr) {
            source_location at = peek().location;
            if (accept_punct("(")) {
                auto* call = m_.make<call_expr>(at, e);
                if (!is_punct(")")) {
                    do {
                        expr* a = parse_expr();
                        if (a == nullptr) {
                            return nullptr;
                        }
                        call->args.push_back(a);
                    } while (accept_punct(","));
                }
                if (!expect_punct(")")) {
                    return nullptr;
                }
                e = call;
            } else if (accept_punct("[")) {
                expr* i = nullptr;
                if (!is_punct("..")) {
                    i = parse_expr();
                    if (i == nullptr) {
                        return nullptr;
                    }
                }
                if (accept_punct("..")) {
                    expr* high = nullptr;
                    if (!is_punct("]")) {
                        high = parse_expr();
                        if (high == nullptr) {
                            return nullptr;
                        }
                    }
                    if (!expect_punct("]")) {
                        return nullptr;
                    }
                    e = m_.make<slice_expr>(at, e, i, high);
                    continue;
                }
                if (!expect_punct("]")) {
                    return nullptr;
                }
                e = m_.make<index_expr>(at, e, i);
            } else if (accept_punct(".")) {
                const token& n = peek();
                if (n.kind != token_kind::identifier) {
                    error(n.location, "expected a field name, found " + describe(n));
                    return nullptr;
                }
                advance();
                e = m_.make<field_expr>(n.location, e, n.text);
            } else if (accept_punct("^")) {
                e = m_.make<deref_expr>(at, e);
            } else {
                return e;
            }
        }
        return nullptr;
    }

    expr* parse_primary() {
        const token& t = peek();
        switch (t.kind) {
        case token_kind::integer: {
            advance();
            auto v = parse_integer_text(t.text);
            if (!v) {
                error(t.location, "invalid integer literal '" + std::string(t.text) + "'");
                return nullptr;
            }
            return m_.make<int_literal_expr>(t.location, std::move(*v));
        }
        case token_kind::floating: {
            advance();
            std::string digits;
            for (char c : t.text) {
                if (c != '_') {
                    digits += c;
                }
            }
            double v = std::strtod(digits.c_str(), nullptr);
            return m_.make<float_literal_expr>(t.location, v, m_.intern(digits));
        }
        case token_kind::character: {
            advance();
            std::string bytes;
            if (!decode(t, bytes)) {
                return nullptr;
            }
            if (bytes.size() != 1) {
                error(t.location, "a character literal must hold exactly one byte");
                return nullptr;
            }
            auto* lit = m_.make<int_literal_expr>(t.location, apint(8, static_cast<u8>(bytes[0])));
            lit->is_char = true;
            return lit;
        }
        case token_kind::string: {
            advance();
            std::string bytes;
            if (!decode(t, bytes)) {
                return nullptr;
            }
            return m_.make<string_literal_expr>(t.location, m_.intern(bytes));
        }
        case token_kind::intrinsic:
            return parse_intrinsic();
        case token_kind::identifier: {
            if (t.text == "true" || t.text == "false") {
                advance();
                return m_.make<bool_literal_expr>(t.location, t.text == "true");
            }
            if (t.text == "null") {
                advance();
                return m_.make<null_literal_expr>(t.location);
            }
            if (is_keyword(t.text)) {
                error(t.location, "expected an expression, found " + describe(t));
                return nullptr;
            }
            if (is_primitive_type_name(t.text)) {
                error(t.location, "expected an expression, found the type " + describe(t));
                return nullptr;
            }
            if (is_punct("{", 1)) {
                type_expr* type_syntax = parse_type();
                return type_syntax == nullptr ? nullptr : parse_aggregate(type_syntax);
            }
            advance();
            return m_.make<name_expr>(t.location, t.text);
        }
        case token_kind::punct:
            if (t.text == "(") {
                advance();
                expr* e = parse_expr();
                if (e == nullptr || !expect_punct(")")) {
                    return nullptr;
                }
                return e;
            }
            if (t.text == "[" || t.text == "<") {
                type_expr* type_syntax = parse_type();
                if (type_syntax == nullptr) {
                    return nullptr;
                }
                if (!is_punct("{")) {
                    error(peek().location, "expected '{' to start an array or vector literal");
                    return nullptr;
                }
                return parse_aggregate(type_syntax);
            }
            break;
        case token_kind::end:
            break;
        }
        error(t.location, "expected an expression, found " + describe(t));
        return nullptr;
    }

    expr* parse_aggregate(type_expr* type_syntax) {
        auto* a = m_.make<aggregate_expr>(type_syntax->location, type_syntax);
        expect_punct("{");
        if (!is_punct("}")) {
            do {
                if (is_punct("}")) {
                    break; // a trailing comma
                }
                aggregate_expr::element element;
                element.location = peek().location;
                if (peek().kind == token_kind::identifier && is_punct(":", 1)) {
                    element.field = advance().text;
                    advance();
                }
                element.value = parse_expr();
                if (element.value == nullptr) {
                    return nullptr;
                }
                a->elements.push_back(element);
            } while (accept_punct(","));
        }
        if (!expect_punct("}")) {
            return nullptr;
        }
        return a;
    }

    expr* parse_intrinsic() {
        const token& t = advance();
        std::string_view name = t.text.substr(1);
        std::optional<intrinsic_kind> kind;
        for (u8 k = 0; k <= static_cast<u8>(intrinsic_kind::cpu_has); ++k) {
            if (intrinsic_name(static_cast<intrinsic_kind>(k)) == name) {
                kind = static_cast<intrinsic_kind>(k);
            }
        }
        if (!kind) {
            error(t.location, "unknown intrinsic '" + std::string(t.text) + "'");
            return nullptr;
        }
        auto* e = m_.make<intrinsic_expr>(t.location, *kind);
        if (!expect_punct("(")) {
            return nullptr;
        }
        bool first = true;
        if (intrinsic_takes_type(*kind)) {
            e->type_arg = parse_type();
            if (e->type_arg == nullptr) {
                return nullptr;
            }
            first = false;
        }
        while (!is_punct(")")) {
            if (!first && !expect_punct(",")) {
                return nullptr;
            }
            first = false;
            expr* a = parse_expr();
            if (a == nullptr) {
                return nullptr;
            }
            e->args.push_back(a);
        }
        advance();
        return e;
    }

    /// Decodes the escapes of a character or string literal token.
    bool decode(const token& t, std::string& out) {
        std::string_view body = t.text.substr(1, t.text.size() - 2);
        for (usize i = 0; i < body.size(); ++i) {
            char c = body[i];
            if (c != '\\') {
                out += c;
                continue;
            }
            source_location at{t.location.file, t.location.offset + 1 + static_cast<u32>(i)};
            if (i + 1 >= body.size()) {
                return error(at, "incomplete escape sequence");
            }
            char e = body[++i];
            switch (e) {
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case '0':
                out += '\0';
                break;
            case '\\':
            case '\'':
            case '"':
                out += e;
                break;
            case 'x': {
                auto hex = [](char h) -> int {
                    if (h >= '0' && h <= '9') {
                        return h - '0';
                    }
                    if (h >= 'a' && h <= 'f') {
                        return h - 'a' + 10;
                    }
                    if (h >= 'A' && h <= 'F') {
                        return h - 'A' + 10;
                    }
                    return -1;
                };
                int hi = i + 1 < body.size() ? hex(body[i + 1]) : -1;
                int lo = i + 2 < body.size() ? hex(body[i + 2]) : -1;
                if (hi < 0 || lo < 0) {
                    return error(at, "\\x needs two hex digits");
                }
                out += static_cast<char>(hi * 16 + lo);
                i += 2;
                break;
            }
            default:
                return error(at, std::string("unknown escape sequence '\\") + e + "'");
            }
        }
        return true;
    }

    module& m_;
    std::vector<token> tokens_;
    diagnostic_engine& diags_;
    usize pos_ = 0;
};

} // namespace

bool is_keyword(std::string_view name) {
    for (std::string_view k : keywords) {
        if (k == name) {
            return true;
        }
    }
    return name == "fun";
}

bool is_primitive_type_name(std::string_view name) {
    if (name == "void" || name == "never" || name == "bool" || name == "usize" || name == "isize" ||
        name == "f16" || name == "bf16" || name == "f32" || name == "f64" || name == "f128" ||
        name == "va_list") {
        return true;
    }
    if (name.size() < 2 || (name[0] != 'i' && name[0] != 'u') || name[1] == '0') {
        return false;
    }
    u32 width = 0;
    for (char c : name.substr(1)) {
        if (!is_digit(c)) {
            return false;
        }
        width = width * 10 + static_cast<u32>(c - '0');
        if (width > 65535) {
            return false;
        }
    }
    return width >= 1;
}

std::unique_ptr<module> parse(const source_manager& sources, u32 file, diagnostic_engine& diags,
                              triple target) {
    std::vector<token> tokens;
    lexer lex(sources.text(file), file, diags);
    if (!lex.run(tokens)) {
        return nullptr;
    }
    auto m = std::make_unique<module>(sources.name(file), target);
    parser p(*m, std::move(tokens), diags);
    if (!p.parse_module()) {
        return nullptr;
    }
    return m;
}

} // namespace alpine::hil
