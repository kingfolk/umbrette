#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <vector>

#include "sql/ast.h"

namespace umb::sql {

void failAt(std::string_view text, uint32_t position, const std::string& what) {
  const std::string_view before = text.substr(0, position);
  const auto line = std::ranges::count(before, '\n') + 1;
  const size_t start = before.rfind('\n');
  throw SqlError(std::format("line {}, column {}: {}", line, position - (start == std::string_view::npos ? 0 : start + 1) + 1, what));
}

namespace {
using namespace ast;

// ---- Words ------------------------------------------------------------------------------------------

struct Token {
  enum class Kind : uint8_t { Word, Quoted, Number, String, Symbol, End };
  Kind kind;
  bool reserved = false; // a word that cannot be a name
  uint32_t position;
  std::string_view text; // words in small letters
};

constexpr std::array kReserved = [] {
  std::array words = std::to_array<std::string_view>(
      {"all",   "and",   "as",   "asc",  "between", "by",   "case",  "cast",   "cross", "desc",  "distinct", "else",   "end",   "exists", "false", "from",  "full",  "group",
       "having", "in",    "inner", "is",   "join",    "left", "like",  "limit",  "not",   "null",  "nulls",    "offset", "on",    "or",     "order", "outer", "right", "select",
       "then",  "true",  "union", "using", "when",    "where", "with", "except", "intersect"});
  std::ranges::sort(words);
  return words;
}();
/// The reserved words that begin with each letter.
constexpr std::array kFirst = [] {
  std::array<uint8_t, 27> first{};
  for (size_t letter = 0; letter < first.size(); ++letter)
    while (first[letter] < kReserved.size() && static_cast<size_t>(kReserved[first[letter]][0] - 'a') < letter) ++first[letter];
  return first;
}();
bool isReserved(std::string_view word) {
  if (word[0] < 'a' || word[0] > 'z') return false;
  for (size_t i = kFirst[static_cast<size_t>(word[0] - 'a')]; i < kFirst[static_cast<size_t>(word[0] - 'a') + 1]; ++i)
    if (kReserved[i] == word) return true;
  return false;
}

constexpr uint8_t kLetter = 1, kUpper = 2, kDigit = 4, kSpace = 8;
constexpr std::array kClasses = [] {
  std::array<uint8_t, 256> classes{};
  for (int c = 'a'; c <= 'z'; ++c) classes[static_cast<size_t>(c)] = kLetter;
  for (int c = 'A'; c <= 'Z'; ++c) classes[static_cast<size_t>(c)] = kLetter | kUpper;
  for (int c = '0'; c <= '9'; ++c) classes[static_cast<size_t>(c)] = kDigit;
  for (size_t c = 128; c < 256; ++c) classes[c] = kLetter; // UTF-8
  classes['_'] = kLetter;
  for (char c : {' ', '\t', '\n', '\r', '\f'}) classes[static_cast<size_t>(c)] = kSpace;
  return classes;
}();
uint8_t classOf(char c) { return kClasses[static_cast<uint8_t>(c)]; }

class Lexer {
public:
  Lexer(std::string_view text, std::pmr::memory_resource* arena) : text_(text), arena_(arena) {
    if (text.size() > UINT32_MAX / 2) throw SqlError("the text is too long");
  }

  Token next() {
    skipSpace();
    const size_t begin = at_;
    const auto token = [&](Token::Kind kind, std::string_view text) { return Token{kind, false, static_cast<uint32_t>(begin), text}; };
    if (at_ == text_.size()) return token(Token::Kind::End, "");
    const char c = text_[at_];
    if (classOf(c) & kLetter) {
      uint8_t all = 0;
      while (at_ < text_.size() && classOf(text_[at_]) & (kLetter | kDigit)) all |= classOf(text_[at_++]);
      std::string_view word = text_.substr(begin, at_ - begin);
      if (all & kUpper) word = copy(word, [](char x) { return x >= 'A' && x <= 'Z' ? static_cast<char>(x + 32) : x; });
      Token t = token(Token::Kind::Word, word);
      t.reserved = isReserved(word);
      return t;
    }
    if (classOf(c) & kDigit || (c == '.' && at_ + 1 < text_.size() && classOf(text_[at_ + 1]) & kDigit)) {
      while (at_ < text_.size() && (classOf(text_[at_]) & kDigit || text_[at_] == '.')) ++at_;
      if (at_ < text_.size() && classOf(text_[at_]) & kLetter) failAt(text_, static_cast<uint32_t>(at_), "a number cannot end like this");
      return token(Token::Kind::Number, text_.substr(begin, at_ - begin));
    }
    if (c == '\'' || c == '"') {
      bool doubled = false;
      for (++at_;; ++at_) {
        if (at_ == text_.size()) failAt(text_, static_cast<uint32_t>(begin), "this quote has no end");
        if (text_[at_] != c) continue;
        if (at_ + 1 == text_.size() || text_[at_ + 1] != c) break;
        doubled = true, ++at_;
      }
      std::string_view s = text_.substr(begin + 1, at_++ - begin - 1);
      if (doubled) {
        char* to = static_cast<char*>(arena_->allocate(s.size(), 1));
        size_t n = 0;
        for (size_t i = 0; i < s.size(); ++i) {
          to[n++] = s[i];
          if (s[i] == c) ++i;
        }
        s = {to, n};
      }
      return token(c == '"' ? Token::Kind::Quoted : Token::Kind::String, s);
    }
    const std::string_view rest = text_.substr(at_);
    for (std::string_view two : {"<=", ">=", "<>", "!=", "::", "||"})
      if (rest.starts_with(two)) {
        at_ += 2;
        return token(Token::Kind::Symbol, two == "!=" ? "<>" : two);
      }
    if (std::string_view("()+-*/%<>=,.;?$").find(c) == std::string_view::npos) failAt(text_, static_cast<uint32_t>(at_), std::format("there is no meaning for '{}'", c));
    ++at_;
    return token(Token::Kind::Symbol, rest.substr(0, 1));
  }

private:
  void skipSpace() {
    for (; at_ < text_.size(); ++at_) {
      if (classOf(text_[at_]) & kSpace) continue;
      const std::string_view rest = text_.substr(at_);
      if (rest.starts_with("--")) {
        at_ = std::min(text_.find('\n', at_), text_.size()) - 1;
        if (at_ + 1 == text_.size()) ++at_;
        if (at_ == text_.size()) return;
      } else if (rest.starts_with("/*")) {
        const size_t end = text_.find("*/", at_ + 2);
        if (end == std::string_view::npos) failAt(text_, static_cast<uint32_t>(at_), "this comment has no end");
        at_ = end + 1;
      } else {
        return;
      }
    }
  }
  template <class F>
  std::string_view copy(std::string_view s, F&& f) {
    char* to = static_cast<char*>(arena_->allocate(s.size(), 1));
    std::ranges::transform(s, to, f);
    return {to, s.size()};
  }

  std::string_view text_;
  std::pmr::memory_resource* arena_;
  size_t at_ = 0;
};

// ---- Sentences --------------------------------------------------------------------------------------

class Parser {
public:
  Parser(std::string_view text, std::pmr::memory_resource* arena) : text_(text), arena_(arena), tokens_(arena), exprs_(arena) {
    tokens_.reserve(text.size() / 4 + 8);
    Lexer lexer(text, arena);
    do tokens_.push_back(lexer.next());
    while (tokens_.back().kind != Token::Kind::End);
  }

  const Select* query() {
    const Select* s = select();
    end();
    return s;
  }

  const CreateTable* createTable() {
    need("create"), need("table");
    CreateTable t{.name = name("a name for the table"), .columns = {}, .keys = {}};
    std::pmr::vector<ColumnDefinition> columns(arena_);
    std::pmr::vector<std::span<const std::string_view>> keys(arena_);
    need("(");
    do {
      const bool primary = isWord("primary");
      if (primary || (isWord("unique") && isSymbol("(", 1))) {
        advance();
        if (primary) need("key");
        const auto list = names();
        for (std::string_view n : list) {
          const auto column = std::ranges::find(columns, n, &ColumnDefinition::name);
          if (column == columns.end()) fail(std::format("there is no column {}", n));
          column->notNull |= primary;
          column->unique |= list.size() == 1;
        }
        if (list.size() > 1) keys.push_back(list);
        continue;
      }
      ColumnDefinition c{.name = name("a name for a column"), .type = type()};
      for (;;) {
        if (accept("not")) need("null"), c.notNull = true;
        else if (accept("primary")) need("key"), c.notNull = c.unique = true;
        else if (accept("unique")) c.unique = true;
        else if (!accept("null")) break;
      }
      columns.push_back(c);
    } while (accept(","));
    need(")");
    end();
    t.columns = keep(columns), t.keys = keep(keys);
    return make(t);
  }

private:
  static constexpr uint32_t kMaxDepth = 200; // so that recursion ends in time

  // ---- Tokens ---------------------------------------------------------------------------------------

  const Token& token(size_t ahead = 0) const { return tokens_[std::min(at_ + ahead, tokens_.size() - 1)]; }
  void advance() { ++at_; }
  [[noreturn]] void fail(const std::string& what) const { failAt(text_, token().position, what); }
  std::string found() const { return token().kind == Token::Kind::End ? "the end" : std::format("'{}'", token().text); }
  /// A word or a symbol.
  bool is(std::string_view s, size_t ahead = 0) const {
    const Token& t = token(ahead);
    return (t.kind == Token::Kind::Word || t.kind == Token::Kind::Symbol) && t.text == s;
  }
  bool isWord(std::string_view s, size_t ahead = 0) const { return token(ahead).kind == Token::Kind::Word && token(ahead).text == s; }
  bool isSymbol(std::string_view s, size_t ahead = 0) const { return token(ahead).kind == Token::Kind::Symbol && token(ahead).text == s; }
  bool accept(std::string_view s) { return is(s) && (advance(), true); }
  void need(std::string_view s) {
    if (!accept(s)) fail(std::format("expected {} and not {}", s, found()));
  }
  void end() {
    accept(";");
    if (token().kind != Token::Kind::End) fail(std::format("expected the end and not {}", found()));
  }
  bool isName() const { return token().kind == Token::Kind::Quoted || (token().kind == Token::Kind::Word && !token().reserved); }
  std::string_view name(std::string_view what) {
    if (!isName()) fail(std::format("expected {} and not {}", what, found()));
    return tokens_[at_++].text;
  }
  std::span<const std::string_view> names() {
    std::pmr::vector<std::string_view> all(arena_);
    need("(");
    do all.push_back(name("a name"));
    while (accept(","));
    need(")");
    return keep(all);
  }

  template <class T>
  const T* make(const T& value) { return new (arena_->allocate(sizeof(T), alignof(T))) T(value); }
  template <class T>
  std::span<const T> keep(const std::pmr::vector<T>& v) { return keep(std::span<const T>(v)); }
  template <class T>
  std::span<const T> keep(std::span<const T> v) {
    if (v.empty()) return {};
    T* to = static_cast<T*>(arena_->allocate(v.size_bytes(), alignof(T)));
    std::ranges::copy(v, to);
    return {to, v.size()};
  }

  struct Nested {
    explicit Nested(Parser* p) : p(p) {
      if (++p->depth_ > kMaxDepth) p->fail("this is nested too deeply");
    }
    ~Nested() { --p->depth_; }
    Parser* p;
  };

  // ---- Queries --------------------------------------------------------------------------------------

  const Select* select() {
    const Nested nested(this);
    Select s{.position = token().position};
    if (accept("with")) {
      if (isWord("recursive")) fail("recursive queries are not supported");
      std::pmr::vector<With> all(arena_);
      do {
        With w{.name = name("a name for the query"), .columns = {}, .query = nullptr};
        if (isSymbol("(")) w.columns = names();
        need("as"), need("(");
        w.query = select();
        need(")");
        all.push_back(w);
      } while (accept(","));
      s.with = keep(all);
    }
    if (accept("(")) { // of its own
      const Select* inner = select();
      need(")");
      if (!s.with.empty()) fail("a query in parentheses after WITH is not supported");
      return inner;
    }
    need("select");
    s.distinct = accept("distinct");
    if (!s.distinct) accept("all");
    std::pmr::vector<Item> items(arena_);
    do {
      Item item{.value = expression()};
      if (accept("as")) item.alias = name("a name");
      else if (isName()) item.alias = name("a name");
      items.push_back(item);
    } while (accept(","));
    s.items = keep(items);
    if (accept("from")) {
      std::pmr::vector<const TableRef*> from(arena_);
      do from.push_back(joined());
      while (accept(","));
      s.from = keep(from);
    }
    if (accept("where")) s.where = expression();
    if (accept("group")) {
      need("by");
      for (const char* several : {"rollup", "cube", "grouping"})
        if (isWord(several) && (isSymbol("(", 1) || isWord("sets", 1))) fail(std::format("{} is not supported", several));
      if (accept("all")) s.groupByAll = true;
      else s.groupBy = expressions();
    }
    if (accept("having")) s.having = expression();
    for (const char* other : {"union", "except", "intersect"})
      if (isWord(other)) fail(std::format("{} is not supported", other));
    if (accept("order")) {
      need("by");
      if (accept("all")) {
        s.orderByAll = true;
      } else {
        std::pmr::vector<Order> order(arena_);
        do {
          Order o{.value = expression()};
          o.descending = accept("desc");
          if (!o.descending) accept("asc");
          if (accept("nulls")) { // else they come last, as in DuckDB
            o.nullsFirst = accept("first");
            if (!o.nullsFirst) need("last");
          }
          order.push_back(o);
        } while (accept(","));
        s.orderBy = keep(order);
      }
    }
    for (int i = 0; i < 2; ++i) {
      if (!s.limit && accept("limit")) s.limit = expression();
      if (!s.offset && accept("offset")) s.offset = expression();
    }
    return make(s);
  }

  const TableRef* joined() {
    const Nested nested(this);
    const TableRef* left = table();
    for (;;) {
      TableRef join{.kind = TableRef::Kind::Inner, .position = token().position, .left = left};
      bool swapped = false;
      if (accept("cross")) join.kind = TableRef::Kind::Cross;
      else if (accept("left")) join.kind = TableRef::Kind::Left, accept("outer");
      else if (accept("right")) join.kind = TableRef::Kind::Left, swapped = true, accept("outer");
      else if (isWord("full")) fail("a full outer join is not supported");
      else if (!accept("inner") && !isWord("join")) return left;
      need("join");
      join.right = table();
      if (swapped) std::swap(join.left, join.right);
      if (join.kind != TableRef::Kind::Cross) {
        if (accept("using")) join.usingColumns = names();
        else need("on"), join.on = expression();
      }
      left = make(join);
    }
  }
  const TableRef* table() {
    TableRef t{.kind = TableRef::Kind::Table, .position = token().position};
    if (accept("(")) {
      if (!isWord("select") && !isWord("with") && !isSymbol("(")) {
        const TableRef* inner = joined();
        need(")");
        return inner;
      }
      t.kind = TableRef::Kind::Query;
      t.query = select();
      need(")");
    } else {
      t.name = name("a table");
      t.alias = t.name;
    }
    if (accept("as")) t.alias = name("a name");
    else if (isName()) t.alias = name("a name");
    if (isSymbol("(") && !t.alias.empty()) t.columns = names();
    return make(t);
  }

  // ---- Expressions ----------------------------------------------------------------------------------

  using Kind = Expr::Kind;
  using Op = Expr::Op;

  std::span<const Expr* const> expressions() {
    const size_t first = exprs_.size(); // what is before belongs to lists around this one
    do {
      const Expr* e = expression();
      exprs_.push_back(e);
    } while (accept(","));
    const auto all = keep(std::span<const Expr* const>(exprs_).subspan(first));
    exprs_.resize(first);
    return all;
  }

  const Expr* binary(Op op, uint32_t position, const Expr* a, const Expr* b) { return make(Expr{.kind = Kind::Binary, .op = op, .position = position, .a = a, .b = b}); }

  const Expr* expression() {
    const Nested nested(this);
    const Expr* a = conjunction();
    while (isWord("or")) {
      const uint32_t position = token().position;
      advance();
      a = binary(Op::Or, position, a, conjunction());
    }
    return a;
  }
  const Expr* conjunction() {
    const Expr* a = negation();
    while (isWord("and")) {
      const uint32_t position = token().position;
      advance();
      a = binary(Op::And, position, a, negation());
    }
    return a;
  }
  const Expr* negation() {
    const Nested nested(this);
    const uint32_t position = token().position;
    if (!accept("not")) return comparison();
    return make(Expr{.kind = Kind::Not, .position = position, .a = negation()});
  }
  const Expr* comparison() {
    const Expr* a = sum();
    for (;;) {
      const Token& t = token();
      const uint32_t position = t.position;
      if (t.kind == Token::Kind::Symbol) {
        const Op op = t.text == "=" ? Op::Equal : t.text == "<>" ? Op::NotEqual : t.text == "<" ? Op::Less : t.text == "<=" ? Op::LessEqual : t.text == ">" ? Op::Greater : t.text == ">=" ? Op::GreaterEqual : Op::Add;
        if (op == Op::Add) return a;
        advance();
        a = binary(op, position, a, sum());
        continue;
      }
      if (t.kind != Token::Kind::Word) return a;
      if (accept("is")) {
        const bool negated = accept("not");
        need("null");
        a = make(Expr{.kind = Kind::IsNull, .negated = negated, .position = position, .a = a});
        continue;
      }
      const bool negated = isWord("not") && (isWord("between", 1) || isWord("in", 1) || isWord("like", 1));
      if (negated) advance();
      if (accept("between")) {
        const Expr* low = sum();
        need("and");
        a = make(Expr{.kind = Kind::Between, .negated = negated, .position = position, .a = a, .b = low, .c = sum()});
      } else if (accept("like")) {
        a = make(Expr{.kind = Kind::Like, .negated = negated, .position = position, .a = a, .b = sum()});
      } else if (accept("in")) {
        need("(");
        Expr e{.kind = Kind::In, .negated = negated, .position = position, .a = a};
        if (isWord("select") || isWord("with")) e.query = select();
        else e.list = expressions();
        need(")");
        a = make(e);
      } else {
        return a;
      }
    }
  }
  const Expr* sum() {
    const Expr* a = product();
    for (;;) {
      const uint32_t position = token().position;
      if (accept("+")) a = binary(Op::Add, position, a, product());
      else if (accept("-")) a = binary(Op::Sub, position, a, product());
      else return a;
    }
  }
  const Expr* product() {
    const Expr* a = factor();
    for (;;) {
      const uint32_t position = token().position;
      if (accept("*")) a = binary(Op::Mul, position, a, factor());
      else if (accept("/")) a = binary(Op::Div, position, a, factor());
      else return a;
    }
  }
  const Expr* factor() {
    const Nested nested(this);
    const uint32_t position = token().position;
    if (accept("-")) return make(Expr{.kind = Kind::Minus, .position = position, .a = factor()});
    if (accept("+")) return factor();
    const Expr* a = primary();
    while (accept("::")) {
      Expr cast{.kind = Kind::Cast, .position = position, .a = a};
      cast.type = type(), cast.amount = digits_;
      a = make(cast);
    }
    return a;
  }

  const Expr* primary() {
    const Token t = token();
    Expr e{.kind = Kind::Column, .position = t.position};
    switch (t.kind) {
    case Token::Kind::End: fail("expected an expression and not the end");
    case Token::Kind::Number: return advance(), e.kind = Kind::Number, e.name = t.text, make(e);
    case Token::Kind::String: return advance(), e.kind = Kind::String, e.name = t.text, make(e);
    case Token::Kind::Symbol:
      if (accept("(")) {
        if (isWord("select") || isWord("with")) {
          e.kind = Kind::Scalar, e.query = select();
          need(")");
          return make(e);
        }
        const Expr* inner = expression();
        need(")");
        return inner;
      }
      if (accept("*")) return e.kind = Kind::Star, make(e);
      if (accept("?")) return e.kind = Kind::Parameter, e.amount = parameters_++, make(e);
      if (accept("$")) {
        e.kind = Kind::Parameter, e.amount = integer() - 1;
        if (e.amount < 0) failAt(text_, t.position, "parameters are counted from 1");
        if (e.amount >= 1000) failAt(text_, t.position, "there can be at most 1000 parameters");
        return make(e);
      }
      fail(std::format("expected an expression and not {}", found()));
    case Token::Kind::Word: {
      if (accept("null")) return e.kind = Kind::Null, make(e);
      if (isWord("true") || isWord("false")) return e.kind = Kind::Bool, e.amount = accept("true") || (advance(), false), make(e);
      if (accept("case")) return caseOf(e);
      if (isSymbol("(", 1)) {
        if (accept("cast")) {
          need("(");
          e.kind = Kind::Cast, e.a = expression();
          need("as");
          e.type = type(), e.amount = digits_;
          need(")");
          return make(e);
        }
        if (accept("exists")) {
          need("(");
          e.kind = Kind::Exists, e.query = select();
          need(")");
          return make(e);
        }
        if (accept("extract")) {
          need("(");
          e.kind = Kind::Extract, e.name = name("a part of a date");
          need("from");
          e.a = expression();
          need(")");
          return make(e);
        }
      }
      if (isWord("date") && token(1).kind == Token::Kind::String) {
        advance(), e.kind = Kind::Date, e.name = token().text, advance();
        return make(e);
      }
      if (isWord("interval") && (token(1).kind == Token::Kind::String || token(1).kind == Token::Kind::Number)) return advance(), interval(e);
      if (t.reserved) fail(std::format("expected an expression and not {}", found()));
      break;
    }
    case Token::Kind::Quoted: break;
    }
    // A name, alone or with what it belongs to, or a function.
    advance();
    e.name = t.text;
    if (accept(".")) {
      e.qualifier = e.name;
      if (accept("*")) return e.kind = Kind::Star, make(e);
      e.name = name("a column");
      return make(e);
    }
    if (t.kind == Token::Kind::Word && accept("(")) return call(e);
    return make(e);
  }
  const Expr* caseOf(Expr& e) {
    e.kind = Kind::Case;
    if (!isWord("when")) e.a = expression();
    std::pmr::vector<const Expr*> list(arena_);
    while (accept("when")) {
      list.push_back(expression());
      need("then");
      list.push_back(expression());
    }
    if (list.empty()) fail(std::format("expected when and not {}", found()));
    if (accept("else")) e.c = expression();
    need("end");
    e.list = keep(list);
    return make(e);
  }
  const Expr* call(Expr& e) {
    const Expr* made = plainCall(e);
    if (isSymbol("(", 1) && (isWord("over") || isWord("filter"))) fail(isWord("over") ? "window functions are not supported" : "filter is not supported");
    return made;
  }
  const Expr* plainCall(Expr& e) {
    e.kind = Kind::Call;
    if (accept(")")) return make(e);
    e.distinct = accept("distinct");
    if (e.name == "substring" || e.name == "substr") { // substring(a from b for c) is substring(a, b, c)
      std::pmr::vector<const Expr*> list(arena_);
      list.push_back(expression());
      if (accept("from")) {
        list.push_back(expression());
        if (accept("for")) list.push_back(expression());
      } else {
        while (accept(",")) list.push_back(expression());
      }
      e.list = keep(list);
    } else {
      e.list = expressions();
    }
    need(")");
    return make(e);
  }
  /// interval '3' month, interval '3 months' or interval 3 month
  const Expr* interval(Expr& e) {
    const Token amount = token();
    advance();
    e.kind = Kind::Interval;
    std::string_view number = amount.text;
    const size_t space = number.find(' ');
    if (space != std::string_view::npos) e.name = number.substr(space + 1), number = number.substr(0, space);
    else e.name = name("a unit of time");
    if (e.name.ends_with('s')) e.name.remove_suffix(1);
    const auto [rest, error] = std::from_chars(number.data(), number.data() + number.size(), e.amount);
    if (error != std::errc() || rest != number.data() + number.size()) failAt(text_, amount.position, std::format("'{}' is not a number of {}s", amount.text, e.name));
    if (e.name != "day" && e.name != "month" && e.name != "year" && e.name != "week") failAt(text_, amount.position, std::format("there is no interval of a {}", e.name));
    return make(e);
  }

  int64_t integer() {
    const Token t = token();
    int64_t n = 0;
    if (t.kind != Token::Kind::Number || std::from_chars(t.text.data(), t.text.data() + t.text.size(), n).ptr != t.text.data() + t.text.size()) fail(std::format("expected a whole number and not {}", found()));
    advance();
    return n;
  }
  Type type() {
    const Token t = token();
    const std::string_view word = name("a type");
    const auto number = [&](int64_t scale, int64_t digits) {
      digits_ = digits;
      return Type{.kind = Type::Kind::Decimal, .scale = static_cast<uint8_t>(scale)};
    };
    for (const auto& [whole, digits] : {std::pair{"integer", 10}, {"int", 10}, {"bigint", 19}, {"smallint", 5}, {"tinyint", 3}, {"int4", 10}, {"int8", 19}})
      if (word == whole) return number(0, digits);
    if (word == "decimal" || word == "numeric") {
      if (!accept("(")) return number(3, 18); // as in DuckDB
      const int64_t precision = integer(), scale = accept(",") ? integer() : 0;
      need(")");
      if (precision < 1 || precision > 38 || scale > precision) failAt(text_, t.position, std::format("there is no decimal({}, {})", precision, scale));
      if (scale > 18) failAt(text_, t.position, "a decimal can only have 18 digits behind the point");
      return number(scale, precision);
    }
    if (word == "varchar" || word == "text" || word == "char" || word == "character" || word == "string") {
      if (word == "character") accept("varying");
      if (accept("(")) integer(), need(")");
      return typeOf<Text>();
    }
    if (word == "date") return typeOf<Date>();
    if (word == "boolean" || word == "bool") return typeOf<bool>();
    if (word == "double") return accept("precision"), typeOf<double>();
    if (word == "float8") return typeOf<double>();
    failAt(text_, t.position, std::format("there is no type {}", word));
  }

  std::string_view text_;
  std::pmr::memory_resource* arena_;
  std::pmr::vector<Token> tokens_;
  std::pmr::vector<const Expr*> exprs_; // of lists that are not finished yet
  size_t at_ = 0;
  uint32_t depth_ = 0;
  int64_t parameters_ = 0;
  int64_t digits_ = 0; // of the decimal that type() has found last
};
} // namespace

std::string_view takeStatement(std::string_view& text) {
  std::pmr::monotonic_buffer_resource arena;
  Lexer lexer(text, &arena);
  Token t = lexer.next();
  while (t.kind != Token::Kind::End && !(t.kind == Token::Kind::Symbol && t.text == ";")) t = lexer.next();
  const std::string_view statement = text.substr(0, t.position);
  text.remove_prefix(t.position + t.text.size());
  return statement;
}
const Select* parseQuery(std::string_view text, std::pmr::memory_resource* arena) { return Parser(text, arena).query(); }
const CreateTable* parseCreateTable(std::string_view text, std::pmr::memory_resource* arena) { return Parser(text, arena).createTable(); }

} // namespace umb::sql
