#pragma once
// An assembler for AArch64 that is fast for the usual instructions.
#include <asmjit/a64.h>

#include <bit>
#include <cstdint>
#include <cstring>

namespace umb {

/// AsmJit finds out how to encode an instruction while it runs, which takes longer than all that we do to choose it. For
/// the forms that make up nearly all of our code, the functions here know the encoding. They write the same bits, and
/// leave all other operands, and the growth of the buffer, to AsmJit.
class Emitter : public asmjit::a64::EmitterExplicitT<Emitter> {
  using Base = asmjit::a64::EmitterExplicitT<Emitter>; // all instructions, by way of _emitI
  using Gp = asmjit::a64::Gp;
  using Mem = asmjit::a64::Mem;
  using Shift = asmjit::arm::Shift;
  using ShiftOp = asmjit::arm::ShiftOp;
  using CondCode = asmjit::a64::CondCode;
  using Label = asmjit::Label;

public:
  asmjit::a64::Assembler assembler;

  template <class... Operands>
  asmjit::Error _emitI(asmjit::InstId id, const Operands&... operands) { return assembler._emitI(id, operands...); }
  Label new_label() { return assembler.new_label(); }
  void bind(const Label& label) { assembler.bind(label); }
  void embed(const void* data, size_t bytes) { assembler.embed(data, bytes); }
  size_t offset() const { return assembler.offset(); }
  asmjit::CodeHolder* code() const { return assembler.code(); }

  // ---- Memory: a base register with an offset that is a multiple of the size, or with an index --------------------
  using Base::ldr, Base::str, Base::ldrb, Base::ldrh, Base::strb, Base::strh, Base::ldp, Base::stp;
  void ldr(const Gp& t, const Mem& m) {
    if (!(t.is_gp64() ? access<3>(0xf9400000, 0xf8600800, t, m) : access<2>(0xb9400000, 0xb8600800, t, m))) Base::ldr(t, m);
  }
  void str(const Gp& t, const Mem& m) {
    if (!(t.is_gp64() ? access<3>(0xf9000000, 0xf8200800, t, m) : access<2>(0xb9000000, 0xb8200800, t, m))) Base::str(t, m);
  }
  void ldrb(const Gp& t, const Mem& m) {
    if (!access<0>(0x39400000, 0x38600800, t, m)) Base::ldrb(t, m);
  }
  void ldrh(const Gp& t, const Mem& m) {
    if (!access<1>(0x79400000, 0x78600800, t, m)) Base::ldrh(t, m);
  }
  void strb(const Gp& t, const Mem& m) {
    if (!access<0>(0x39000000, 0x38200800, t, m)) Base::strb(t, m);
  }
  void strh(const Gp& t, const Mem& m) {
    if (!access<1>(0x79000000, 0x78200800, t, m)) Base::strh(t, m);
  }
  void ldp(const Gp& t, const Gp& u, const Mem& m) {
    if (!pair(0xa9400000, t, u, m)) Base::ldp(t, u, m);
  }
  void stp(const Gp& t, const Gp& u, const Mem& m) {
    if (!pair(0xa9000000, t, u, m)) Base::stp(t, u, m);
  }

  // ---- Values -----------------------------------------------------------------------------------------------------
  using Base::mov, Base::add, Base::sub, Base::adds, Base::subs, Base::cmp, Base::ccmp, Base::mul, Base::madd, Base::lsr, Base::and_, Base::cset, Base::csel;
  void mov(const Gp& d, const Gp& n) {
    if (!three(0x2a0003e0, d, n)) Base::mov(d, n);
  }
  /// One move is enough if all bits are in the same 16. There is another way if these are all ones.
  void mov(const Gp& d, uint64_t imm) {
    if (!d.is_gp64()) imm &= UINT32_MAX;
    const uint32_t part = imm ? static_cast<uint32_t>(std::countr_zero(imm)) / 16 : 0;
    const uint64_t bits = imm >> part * 16;
    if (bits >= UINT16_MAX || !isPlain(d) || !hasRoom()) return void(Base::mov(d, imm));
    put(0x52800000 | size(d) | part << 21 | static_cast<uint32_t>(bits) << 5 | d.id());
  }
  void add(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x0b000000, d, n, m)) Base::add(d, n, m);
  }
  void sub(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x4b000000, d, n, m)) Base::sub(d, n, m);
  }
  void adds(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x2b000000, d, n, m)) Base::adds(d, n, m);
  }
  void subs(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x6b000000, d, n, m)) Base::subs(d, n, m);
  }
  void add(const Gp& d, const Gp& n, const Gp& m, const Shift& shift) {
    if (shift.op() != ShiftOp::kLSL || shift.value() > 31 || !three(0x0b000000 | shift.value() << 10, d, n, m)) Base::add(d, n, m, shift);
  }
  void add(const Gp& d, const Gp& n, uint64_t imm) {
    if (!immediate(0x11000000, d, n, imm)) Base::add(d, n, imm);
  }
  void sub(const Gp& d, const Gp& n, uint64_t imm) {
    if (!immediate(0x51000000, d, n, imm)) Base::sub(d, n, imm);
  }
  void cmp(const Gp& n, const Gp& m) {
    if (!isPlain(n) || !isPlain(m) || !hasRoom()) return void(Base::cmp(n, m));
    put(0x6b00001f | size(n) | m.id() << 16 | n.id() << 5);
  }
  void cmp(const Gp& n, uint64_t imm) {
    if (imm >= 4096 || !isPlain(n) || !hasRoom()) return void(Base::cmp(n, imm));
    put(0x7100001f | size(n) | static_cast<uint32_t>(imm) << 10 | n.id() << 5);
  }
  void ccmp(const Gp& n, const Gp& m, uint32_t flags, CondCode condition) {
    if (!isPlain(n) || !isPlain(m) || flags > 15 || !hasRoom()) return void(Base::ccmp(n, m, flags, condition));
    put(0x7a400000 | size(n) | m.id() << 16 | bitsOf(condition) << 12 | n.id() << 5 | flags);
  }
  void ccmp(const Gp& n, uint64_t imm, uint32_t flags, CondCode condition) {
    if (!isPlain(n) || imm > 31 || flags > 15 || !hasRoom()) return void(Base::ccmp(n, imm, flags, condition));
    put(0x7a400800 | size(n) | static_cast<uint32_t>(imm) << 16 | bitsOf(condition) << 12 | n.id() << 5 | flags);
  }
  void mul(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x1b007c00, d, n, m)) Base::mul(d, n, m);
  }
  void madd(const Gp& d, const Gp& n, const Gp& m, const Gp& a) {
    if (!isPlain(a) || !three(0x1b000000 | a.id() << 10, d, n, m)) Base::madd(d, n, m, a);
  }
  void lsr(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x1ac02400, d, n, m)) Base::lsr(d, n, m);
  }
  void and_(const Gp& d, const Gp& n, const Gp& m) {
    if (!three(0x0a000000, d, n, m)) Base::and_(d, n, m);
  }
  void cset(const Gp& d, CondCode condition) {
    if (!isPlain(d) || !hasRoom()) return void(Base::cset(d, condition));
    put(0x1a9f07e0 | size(d) | (bitsOf(condition) ^ 1) << 12 | d.id());
  }
  void csel(const Gp& d, const Gp& n, const Gp& m, CondCode condition) {
    if (!three(0x1a800000 | bitsOf(condition) << 12, d, n, m)) Base::csel(d, n, m, condition);
  }

  // ---- Jumps to labels --------------------------------------------------------------------------------------------
  using Base::b, Base::cbz, Base::cbnz;
  void b(const Label& to) {
    if (!jump<26, 0>(0x14000000, to)) Base::b(to);
  }
  void b(CondCode condition, const Label& to) {
    if (condition == CondCode::kAL || !jump<19, 5>(0x54000000 | bitsOf(condition), to)) Base::b(condition, to);
  }
  void b_eq(const Label& to) { b(CondCode::kEQ, to); }
  void b_ne(const Label& to) { b(CondCode::kNE, to); }
  void b_hs(const Label& to) { b(CondCode::kHS, to); }
  void b_lo(const Label& to) { b(CondCode::kLO, to); }
  void b_ls(const Label& to) { b(CondCode::kLS, to); }
  void b_vs(const Label& to) { b(CondCode::kVS, to); }
  void cbz(const Gp& r, const Label& to) {
    if (!isPlain(r) || !jump<19, 5>(0x34000000 | size(r) | r.id(), to)) Base::cbz(r, to);
  }
  void cbnz(const Gp& r, const Label& to) {
    if (!isPlain(r) || !jump<19, 5>(0x35000000 | size(r) | r.id(), to)) Base::cbnz(r, to);
  }

private:
  /// Neither the stack pointer nor the zero register.
  static bool isPlain(const Gp& r) { return r.id() < 31; }
  static uint32_t size(const Gp& r) { return static_cast<uint32_t>(r.is_gp64()) << 31; }
  static uint32_t bitsOf(CondCode c) { return (static_cast<uint32_t>(c) - 2) & 15; } // AsmJit has "always" first
  bool hasRoom() const { return assembler.remaining_space() >= sizeof(uint32_t); }
  void put(uint32_t instruction) {
    std::memcpy(assembler._buffer_ptr, &instruction, sizeof(instruction));
    assembler._buffer_ptr += sizeof(instruction);
    assembler._section->buffer()._size = assembler.offset();
  }

  /// Registers of one size at their usual places. Without `m`, `n` is in its place.
  bool three(uint32_t code, const Gp& d, const Gp& n, const Gp& m) {
    if (!isPlain(d) || !isPlain(n) || !isPlain(m) || !hasRoom()) return false;
    put(code | size(d) | m.id() << 16 | n.id() << 5 | d.id());
    return true;
  }
  bool three(uint32_t code, const Gp& d, const Gp& m) {
    if (!isPlain(d) || !isPlain(m) || !hasRoom()) return false;
    put(code | size(d) | m.id() << 16 | d.id());
    return true;
  }
  bool immediate(uint32_t code, const Gp& d, const Gp& n, uint64_t imm) {
    if (imm >= 4096 || !isPlain(d) || !isPlain(n) || !hasRoom()) return false;
    put(code | size(d) | static_cast<uint32_t>(imm) << 10 | n.id() << 5 | d.id());
    return true;
  }

  static uint32_t signatureOf(const Mem& m) { return m.signature().bits(); }
  static constexpr uint32_t kOffset = Mem(asmjit::a64::x0, 0).signature().bits();
  static constexpr uint32_t kIndex = Mem(asmjit::a64::x0, asmjit::a64::x0).signature().bits();
  template <unsigned kLog>
  bool access(uint32_t withOffset, uint32_t withIndex, const Gp& t, const Mem& m) {
    if (!isPlain(t) || !hasRoom()) return false;
    if (signatureOf(m) == kOffset) {
      const auto offset = static_cast<uint32_t>(m.offset_lo32());
      if (offset & ((1u << kLog) - 1) || offset >> kLog >= 4096 || m.base_id() > 31) return false;
      put(withOffset | offset >> kLog << 10 | m.base_id() << 5 | t.id());
      return true;
    }
    // An index of 64 bits that is not shifted, or by the size.
    constexpr uint32_t kShifted = kIndex | static_cast<uint32_t>(ShiftOp::kLSL) << Mem::kSignatureMemShiftOpShift | kLog << Mem::kSignatureMemShiftValueShift;
    const bool shifted = kLog && signatureOf(m) == kShifted;
    if ((signatureOf(m) != kIndex && !shifted) || m.base_id() > 31 || m.index_id() >= 31) return false;
    put(withIndex | m.index_id() << 16 | 3u << 13 | static_cast<uint32_t>(shifted) << 12 | m.base_id() << 5 | t.id());
    return true;
  }
  bool pair(uint32_t code, const Gp& t, const Gp& u, const Mem& m) {
    const int32_t offset = m.offset_lo32();
    if (!t.is_gp64() || !isPlain(t) || !isPlain(u) || signatureOf(m) != kOffset || m.base_id() > 31 || offset % 8 || offset < -512 || offset > 504 || !hasRoom()) return false;
    put(code | (static_cast<uint32_t>(offset / 8) & 127) << 15 | u.id() << 10 | m.base_id() << 5 | t.id());
    return true;
  }
  /// The distance has kBits bits above kShift. If it is not known yet, AsmJit adds it when it binds the label.
  template <unsigned kBits, unsigned kShift>
  bool jump(uint32_t code, const Label& to) {
    asmjit::CodeHolder& holder = *assembler.code();
    if (!hasRoom() || !holder.is_label_valid(to)) return false;
    asmjit::LabelEntry& label = holder.label_entry_of(to);
    if (label.is_bound()) {
      const int64_t distance = (static_cast<int64_t>(label.offset()) - static_cast<int64_t>(offset())) / 4;
      if (distance < -(int64_t{1} << (kBits - 1)) || distance >= int64_t{1} << (kBits - 1)) return false;
      code |= (static_cast<uint32_t>(distance) & ((1u << kBits) - 1)) << kShift;
    } else {
      asmjit::OffsetFormat format;
      format.reset_to_imm_value(asmjit::OffsetType::kSignedOffset, 4, kShift, kBits, 2);
      if (!holder.new_fixup(label, assembler._section->section_id(), offset(), 0, format)) return false;
    }
    put(code);
    return true;
  }
};

} // namespace umb
