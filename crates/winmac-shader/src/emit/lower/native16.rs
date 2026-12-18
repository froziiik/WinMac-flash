//! Native binary16 arithmetic (`Mac::native_f16`, `emit::Options::native_f16`,
//! `WINMAC_NATIVE_F16=1`).
//!
//! Without it an f16 addition, multiplication or multiply-add is computed in
//! f32 from operands widened with `legacyF16ToF32` and narrowed back with a
//! written nearest-even rounding ([`Lower::narrow16`], about 20 operations a
//! result), so a packed multiply-add costs about 60 to 80 operations. With
//! it the operands stay halves (`trunc` to i16, `bitcast` to `half`), the
//! arithmetic is the host's binary16 ALU, and the result's bits come back with
//! a `bitcast` and a `zext`: about 10 operations for the packed form.
//!
//! Exact where the host's binary16 arithmetic rounds once to nearest even and
//! keeps denormals, as the console's does with MODE's default 16-bit round
//! mode. The fused form is `dx.op.tertiary.f16` (FMad). A program point whose
//! 16-bit round mode is toward zero keeps the written forms.
//!
//! The source modifiers act on the sign bit (abs clears it, neg flips it), as
//! the hardware's do, NaNs included.

use super::*;

impl Lower<'_> {
    /// Whether f16 arithmetic at this program point is the host's binary16.
    pub(super) fn native16(&self) -> bool {
        self.mode16 != Some(3) && (self.x.mac.native_f16 || super::host16::forced("WINMAC_NATIVE_F16"))
    }

    /// The f16 in the low 16 bits of `bits` as a `half`.
    pub(super) fn half_of(&mut self, bits: V) -> V {
        let c = self.cur;
        self.s.flags |= flags::NATIVE16;
        let i16t = self.s.m.int(16);
        let ht = self.s.m.half();
        let t = self.s.m.cast(c, Cast::Trunc, bits, i16t);
        self.s.m.cast(c, Cast::Bitcast, t, ht)
    }

    /// The bits of the `half` `h` in the low 16 bits of an i32, the rest zero.
    pub(super) fn bits_of(&mut self, h: V) -> V {
        let c = self.cur;
        let i16t = self.s.m.int(16);
        let i32t = self.s.t.i32;
        let t = self.s.m.cast(c, Cast::Bitcast, h, i16t);
        self.s.m.cast(c, Cast::ZExt, t, i32t)
    }

    /// `bits` (an f16 in the low 16 bits) with an abs and a neg modifier
    /// applied to its sign bit, as a `half`.
    pub(super) fn half_with(&mut self, bits: V, abs: bool, neg: bool) -> V {
        let c = self.cur;
        let mut x = bits;
        if abs {
            let m = self.s.m.i32(0x7FFF);
            x = self.s.m.bin(c, Bin::And, x, m);
        }
        if neg {
            let m = self.s.m.i32(0x8000);
            x = self.s.m.bin(c, Bin::Xor, x, m);
        }
        self.half_of(x)
    }

    /// `a * b + c` of three halves, fused (`dx.op.tertiary.f16`, FMad).
    pub(super) fn fma_half(&mut self, a: V, b: V, c: V) -> V {
        let ht = self.s.m.half();
        self.s.op(self.cur, "tertiary.f16", Attr::ReadNone, ht, 46, &[a, b, c])
    }

    /// Scalar native binary16 lowering for [`Lower::valu16`]. Returns `None`
    /// when the instruction is not eligible for native binary16 arithmetic.
    pub(super) fn try_native16_scalar(&mut self, inst: &Inst, name: &str, guard: Option<V>) -> Option<Result<(), Why>> {
        let Fields::Valu(v) = &inst.fields else {
            return None;
        };
        if !(self.native16()
            && v.omod == 0
            && !v.clamp
            && matches!(
                name,
                "v_add_f16" | "v_sub_f16" | "v_subrev_f16" | "v_mul_f16" | "v_fma_f16" | "v_fmac_f16"
            ))
        {
            return None;
        }
        Some(self.lower_native16_scalar(inst, name, guard))
    }

    fn lower_native16_scalar(&mut self, inst: &Inst, name: &str, guard: Option<V>) -> Result<(), Why> {
        let Fields::Valu(v) = &inst.fields else {
            unreachable!()
        };
        let c = self.cur;
        let half = |l: &mut Self, k: usize| -> Result<V, Why> {
            let h = l.half_src(inst, k)?;
            Ok(l.half_with(h, v.abs >> k & 1 != 0, v.neg >> k & 1 != 0))
        };
        let (a, b) = (half(self, 0)?, half(self, 1)?);
        let r = match name {
            "v_add_f16" => self.s.m.bin(c, Bin::Add, a, b),
            "v_sub_f16" => self.s.m.bin(c, Bin::Sub, a, b),
            "v_subrev_f16" => self.s.m.bin(c, Bin::Sub, b, a),
            "v_mul_f16" => self.s.m.bin(c, Bin::Mul, a, b),
            _ => {
                let acc = if name == "v_fmac_f16" {
                    // The accumulator is the destination's half that is written.
                    let Some(Operand::Vector { reg, .. }) = v.dst else {
                        return Err("an accumulator");
                    };
                    let x = self.i32_of(inst.read(Reg::V(reg)).ok_or("an accumulator")?)?;
                    let x = if v.opsel >> 3 & 1 != 0 {
                        let k16 = self.s.m.i32(16);
                        self.s.m.bin(c, Bin::LShr, x, k16)
                    } else {
                        x
                    };
                    let m = self.s.m.i32(0xFFFF);
                    let x = self.s.m.bin(c, Bin::And, x, m);
                    self.half_of(x)
                } else {
                    half(self, 2)?
                };
                self.fma_half(a, b, acc)
            }
        };
        let bits = self.bits_of(r);
        self.write_half(inst, bits, guard)
    }

    /// Packed native binary16 lowering for [`Lower::packed16`]. Returns `None`
    /// when the instruction is not eligible for native binary16 arithmetic.
    pub(super) fn try_native16_packed(
        &mut self,
        inst: &Inst,
        op: &str,
        n: usize,
        float: bool,
        guard: Option<V>,
    ) -> Option<Result<(), Why>> {
        let Fields::Valu(v) = &inst.fields else {
            return None;
        };
        if !(float && !v.clamp && matches!(op, "add_f16" | "mul_f16" | "fma_f16" | "fmac_f16") && self.native16()) {
            return None;
        }
        Some(self.lower_native16_packed(inst, op, n, guard))
    }

    fn lower_native16_packed(&mut self, inst: &Inst, op: &str, n: usize, guard: Option<V>) -> Result<(), Why> {
        let Fields::Valu(v) = &inst.fields else {
            unreachable!()
        };
        let c = self.cur;
        let mut halves = Vec::new();
        for high in [false, true] {
            let mut xs = Vec::new();
            for k in 0..n {
                let h = if op == "fmac_f16" {
                    self.fmac_half(inst, k, high)?
                } else {
                    self.packed_src(inst, k, high, true)?
                };
                let neg = if high { v.neg_hi } else { v.neg };
                xs.push(self.half_with(h, false, neg >> k & 1 != 0));
            }
            let r = match op {
                "add_f16" => self.s.m.bin(c, Bin::Add, xs[0], xs[1]),
                "mul_f16" => self.s.m.bin(c, Bin::Mul, xs[0], xs[1]),
                _ => self.fma_half(xs[0], xs[1], xs[2]),
            };
            halves.push(self.bits_of(r));
        }
        let k16 = self.s.m.i32(16);
        let hi = self.s.m.bin(c, Bin::Shl, halves[1], k16);
        let r = self.s.m.bin(c, Bin::Or, halves[0], hi);
        let Some(Operand::Vector { reg, .. }) = v.dst else {
            return Err("a packed result outside a VGPR");
        };
        self.write(inst, Reg::V(reg), r, guard);
        Ok(())
    }
}
