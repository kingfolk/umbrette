// The Emitter has to write what AsmJit writes, whatever the operands are.
#include <array>
#include <cstring>
#include <format>
#include <random>
#include <vector>

#include "check.h"
#include "umb/emitter_a64.h"

namespace {
namespace a64 = asmjit::a64;
using a64::CondCode, a64::Gp, a64::Mem;
using asmjit::Label;

struct NoErrors : asmjit::ErrorHandler { // not every combination of operands exists
  uint32_t count = 0;
  void handle_error(asmjit::Error, const char*, asmjit::BaseEmitter*) override { ++count; }
};

/// What `write` makes with this kind of assembler.
struct Code {
  std::vector<uint32_t> words;
  uint32_t errors;
  bool operator==(const Code&) const = default;
};
template <class Assembler, class F>
Code codeOf(F&& write) {
  asmjit::CodeHolder code;
  NoErrors errors;
  code.init(asmjit::Environment(asmjit::Arch::kAArch64));
  code.set_error_handler(&errors);
  Assembler a;
  if constexpr (requires { a.assembler; }) code.attach(&a.assembler);
  else code.attach(&a);
  write(a);
  const auto& buffer = code.text_section()->buffer();
  Code result{std::vector<uint32_t>(buffer.size() / sizeof(uint32_t)), errors.count};
  std::memcpy(result.words.data(), buffer.data(), buffer.size());
  return result;
}

/// The same instructions with both. Says which one differs.
template <class F>
void compare(const char* name, F&& write) {
  const Code fast = codeOf<umb::Emitter>(write), right = codeOf<a64::Assembler>(write);
  static int reported = 0;
  if (fast == right || ++reported > 10) return;
  size_t at = 0;
  while (at < std::min(fast.words.size(), right.words.size()) && fast.words[at] == right.words[at]) ++at;
  const auto word = [&](const Code& c) { return at < c.words.size() ? c.words[at] : 0; };
  check(false, std::format("{}: word {} is {:08x} and not {:08x}, {} and {} words, {} and {} errors", name, at, word(fast), word(right), fast.words.size(),
                           right.words.size(), fast.errors, right.errors));
}
} // namespace

void testEmitter() {
  const std::array registers{a64::x0, a64::x1, a64::x7, a64::x16, a64::x19, a64::x29, a64::x30, a64::sp, a64::xzr};
  const std::array conditions{CondCode::kEQ, CondCode::kNE, CondCode::kHS, CondCode::kLO, CondCode::kMI, CondCode::kPL, CondCode::kVS, CondCode::kVC,
                              CondCode::kHI, CondCode::kLS, CondCode::kGE, CondCode::kLT, CondCode::kGT, CondCode::kLE};
  std::vector<uint64_t> numbers{0, 1, 2, 15, 16, 31, 32, 255, 4095, 4096, 4097, 8192, 65535, 65536, 0x10001, 0xff00ff, 0xffff0000, 0xffffffff, 0x100000000, 0xffff00000000, 0xfff000000000000, 0xaaaaaaaaaaaaaaaa};
  for (const uint64_t n : std::vector(numbers)) numbers.push_back(-n), numbers.push_back(~n);
  std::mt19937_64 random(1);
  for (int i = 0; i < 50; ++i) numbers.push_back(random() >> random() % 64);

  const auto sizes = [](const Gp& r) { return std::array{r, Gp(r.w())}; };
  for (const Gp& d : registers)
    for (const Gp& n : registers) {
      for (const bool narrow : {false, true}) {
        const auto sized = [&](const Gp& r) { return narrow ? Gp(r.w()) : r; };
        const Gp to = sized(d), from = sized(n);
        compare("two registers", [&](auto& a) {
          a.mov(to, from), a.cmp(to, from);
          for (CondCode c : conditions) a.cset(to, c), a.ccmp(to, from, 2, c), a.ccmp(to, 31, 0, c), a.ccmp(to, 32, 0, c), a.ccmp(to, 0, 15, c);
        });
        compare("three registers", [&](auto& a) {
          for (const Gp& r : registers) {
            const Gp m = sized(r);
            a.add(to, from, m), a.sub(to, from, m), a.adds(to, from, m), a.subs(to, from, m);
            a.mul(to, from, m), a.madd(to, from, m, from), a.madd(to, to, from, m), a.lsr(to, from, m), a.and_(to, from, m);
            for (unsigned shift : {0, 1, 3, 31, 32, 63}) a.add(to, from, m, a64::lsl(shift)), a.add(to, from, m, a64::asr(shift));
            a.csel(to, from, m, CondCode::kHS), a.csel(to, from, m, CondCode::kLE);
          }
        });
        compare("a number", [&](auto& a) {
          for (uint64_t v : numbers) {
            a.add(to, from, v), a.sub(to, from, v), a.cmp(from, v);
            if (v <= INT64_MAX) a.add(to, from, static_cast<unsigned>(v)), a.mov(to, static_cast<int>(v));
            a.mov(to, v);
          }
        });
      }
      compare("memory", [&](auto& a) {
        std::vector<Mem> places;
        for (int32_t offset : {0, 1, 2, 3, 4, 7, 8, 12, 16, 248, 255, 256, 257, 504, 512, 520, 4095, 4096, 8190, 8192, 16380, 16384, 32760, 32768, 32769, -1, -8, -256, -264, -512, -520}) places.push_back(a64::ptr(n, offset));
        for (const Gp& index : registers) {
          places.push_back(a64::ptr(n, index));
          for (unsigned shift : {0, 1, 2, 3}) places.push_back(a64::ptr(n, index, a64::lsl(shift)));
          places.push_back(a64::ptr(n, Gp(index.w()), a64::uxtw(2)));
        }
        places.push_back(a64::ptr_pre(n, 16)), places.push_back(a64::ptr_post(n, 16));
        for (const Mem& m : places) {
          for (const Gp& t : sizes(d)) a.ldr(t, m), a.str(t, m), a.ldp(t, t.is_gp64() ? a64::x9 : a64::w9, m), a.stp(t, t.is_gp64() ? a64::x9 : a64::w9, m);
          a.ldrb(d.w(), m), a.strb(d.w(), m), a.ldrh(d.w(), m), a.strh(d.w(), m);
          a.ldr(a64::d1, m), a.str(a64::q2, m);
        }
      });
    }

  // Jumps in both directions, also so far that the buffer has to grow on the way.
  for (const size_t between : {0, 1, 100, 10'000})
    compare("jumps", [&](auto& a) {
      const Label back = a.new_label(), ahead = a.new_label();
      const auto jumps = [&](const Label& to) {
        a.b(to), a.b_eq(to), a.b_ne(to), a.b_hs(to), a.b_lo(to), a.b_ls(to), a.b_vs(to);
        for (CondCode c : conditions) a.b(c, to);
        a.b(CondCode::kAL, to);
        for (const Gp& r : registers) a.cbz(r, to), a.cbnz(r, to), a.cbz(Gp(r.w()), to), a.tbz(r, 3, to);
      };
      jumps(ahead);
      a.bind(back);
      for (size_t i = 0; i < between; ++i) a.add(a64::x1, a64::x1, 1);
      jumps(back);
      a.bind(ahead);
      jumps(back), jumps(ahead);
    });
}
