//! [`GUARD`](super::GUARD): work only one side of a select reads goes behind
//! a branch on the select's condition. Mac.
//!
//! The lowering computes a guarded instruction in every lane and chooses
//! between its result and the register's old value (`select(exec, new,
//! old)`), so a lane pays for texture reads and arithmetic it throws away.
//! Here the instructions that nothing but the chosen side of such selects
//! reads move into a block of their own, and the selects become joins:
//!
//! ```text
//! x = <reads, arithmetic>          br c, arm, join
//! r = select(c, x, old)      =>    arm:  x = <reads, arithmetic>; br join
//!                                  join: r = phi [x, arm], [old, b]
//! ```
//!
//! Exact: what moves has no effect, does not depend on which lanes run it
//! (no wave or quad operation, no implicit derivative), and no read moves
//! past a store, atomic or barrier. The branch is each lane's own, with no
//! vote over the wave: Apple GPUs skip a block no lane of the SIMD group
//! takes by themselves. So pixel programs may have it as well (a helper
//! lane takes the side its own condition says).
//!
//! A register written again and again under one guard is a chain of selects,
//! each one's old value the select before. [`Module::narrow_guarded`] first
//! takes the chain apart: a value read only where a condition is known gets
//! the side of a select on it that is taken there. It does not look through
//! what a wrong operand could harm in a lane that throws the result away
//! (the address or handle of a read, a divisor).
//!
//! The idea and the cost limits are adapted from earlier GPL-3.0-or-later
//! projects (see NOTICE), which vote over the wave and keep the selects.

use std::collections::{HashMap, HashSet};

use super::super::{Bin, Module, Op, Term, TypeDef, V, for_each_operand, successors};
use super::Effect;

/// The least a moved arm must cost ([`Module::arm_cost`]'s units).
const MIN_COST: u32 = 24;
/// Without a texture read or [`MIN_READS`] others: the least instructions.
const MIN_INSTS: usize = 18;
const MIN_READS: u32 = 3;
/// How far before its last select an arm is looked for.
const MAX_SCAN: usize = 256;
/// Branches added to one program, and the blocks past which none is.
const MAX_GATES: usize = 32;
const MAX_BLOCKS: usize = 2048;

/// Selects on one condition and the instructions only one side of them reads.
struct Gate {
    cond: V,
    /// The side whose instructions move: the one taken where `cond` holds.
    when: bool,
    /// The selects, in order, and the place after the last one.
    selects: Vec<u32>,
    end: usize,
    /// In order.
    moved: Vec<u32>,
    cost: u32,
}

/// What may move behind a branch, and what it costs.
#[derive(Default)]
struct Arm {
    insts: Vec<u32>,
    cost: u32,
    textures: u32,
    reads: u32,
}

/// Whether `arm` is worth a branch where the least cost is `least`.
fn worth(least: u32, arm: &Arm) -> bool {
    arm.cost >= least
        && (least < MIN_COST || arm.textures > 0 || arm.reads >= MIN_READS || arm.insts.len() >= MIN_INSTS)
}

/// Conditions known where a value is read.
type Known = Vec<(V, bool)>;
/// The most of them kept for one value.
const MAX_KNOWN: usize = 12;

impl Module {
    /// Adds to `known` that `c` is `holds`, and what `c` was made of.
    fn know(&self, c: V, holds: bool, known: &mut Known, depth: u32) {
        if known.len() >= MAX_KNOWN || known.contains(&(c, holds)) {
            return;
        }
        known.push((c, holds));
        let V::Inst(i) = c else { return };
        if depth == 0 {
            return;
        }
        match self.insts[i as usize].op {
            Op::Bin(Bin::And, a, b) if holds => {
                self.know(a, true, known, depth - 1);
                self.know(b, true, known, depth - 1);
            }
            Op::Bin(Bin::Or, a, b) if !holds => {
                self.know(a, false, known, depth - 1);
                self.know(b, false, known, depth - 1);
            }
            Op::Bin(Bin::Xor, a, b) => {
                if let Some((1, k)) = self.int_k(b) {
                    self.know(a, holds != (k != 0), known, depth - 1);
                }
            }
            _ => {}
        }
    }

    /// Gives each reader of a select the side taken where the reader's own
    /// result is used, within a block. Returns whether anything changed.
    pub(super) fn narrow_guarded(&mut self) -> bool {
        let effects = self.effects();
        let mut block_of = vec![usize::MAX; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            for &i in &blk.body {
                block_of[i as usize] = b;
            }
        }
        // What is known at every reader so far; read from elsewhere: nothing.
        let mut known: Vec<Option<Known>> = vec![None; self.insts.len()];
        for (b, blk) in self.blocks.iter().enumerate() {
            let mut elsewhere = |v: V| {
                if let V::Inst(u) = v {
                    known[u as usize] = Some(Vec::new());
                }
            };
            for &i in &blk.phis {
                for_each_operand(&self.insts[i as usize].op, &mut elsewhere);
            }
            if let Some(Term::CondBr(c, ..)) = blk.term {
                elsewhere(c);
            }
            for &i in &blk.body {
                for_each_operand(&self.insts[i as usize].op, |v| {
                    if matches!(v, V::Inst(u) if block_of[u as usize] != b) {
                        elsewhere(v);
                    }
                });
            }
        }
        let mut changed = false;
        for b in 0..self.blocks.len() {
            for n in (0..self.blocks[b].body.len()).rev() {
                let i = self.blocks[b].body[n] as usize;
                let here = known[i].take().unwrap_or_default();
                let mut op = self.insts[i].op.clone();
                let mut give = |v: &mut V, at: &Known| {
                    // Only selects of this block: what they choose between is
                    // then met later in this walk, or known to be read here.
                    while let V::Inst(u) = *v
                        && block_of[u as usize] == b
                        && let Op::Select(c, t, f) = self.insts[u as usize].op
                        && let Some(&(_, holds)) = at.iter().find(|k| k.0 == c)
                    {
                        *v = if holds { t } else { f };
                        changed = true;
                    }
                    if let V::Inst(u) = *v {
                        match &mut known[u as usize] {
                            Some(all) => all.retain(|k| at.contains(k)),
                            none => *none = Some(at.clone()),
                        }
                    }
                };
                let nothing = Vec::new();
                match &mut op {
                    Op::Select(c, t, f) => {
                        let (mut yes, mut no) = (here.clone(), here.clone());
                        self.know(*c, true, &mut yes, 4);
                        self.know(*c, false, &mut no, 4);
                        give(t, &yes);
                        give(f, &no);
                        give(c, &nothing);
                    }
                    op => {
                        let open = match op {
                            Op::Bin(Bin::SDiv | Bin::UDiv | Bin::URem, ..) => false,
                            Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) => true,
                            Op::Call(f, _) => {
                                let name = &self.funcs[*f as usize].name;
                                effects[*f as usize] == Effect::Pure
                                    && ["unary", "binary", "tertiary", "dot", "legacyF"]
                                        .iter()
                                        .any(|p| name.strip_prefix("dx.op.").is_some_and(|n| n.starts_with(p)))
                                    && self.arm_cost(i as u32).is_some()
                            }
                            _ => false,
                        };
                        super::map_operands(op, |mut v| {
                            give(&mut v, if open { &here } else { &nothing });
                            v
                        });
                    }
                }
                self.insts[i].op = op;
            }
        }
        changed
    }

    /// Runs the pass; returns how many branches it added.
    pub(super) fn guard_arms(&mut self) -> usize {
        self.guard_arms_from(MIN_COST)
    }

    /// [`Module::guard_arms`] for arms that cost `least` or more (tests: 1, every arm there is).
    pub(super) fn guard_arms_from(&mut self, least: u32) -> usize {
        if self.blocks.is_empty() || self.blocks.len() > MAX_BLOCKS {
            return 0;
        }
        let reached = self.reached();
        let effects = self.effects();
        let mut uses = vec![0u32; self.insts.len()];
        for blk in &self.blocks {
            for &i in blk.phis.iter().chain(&blk.body) {
                for_each_operand(&self.insts[i as usize].op, |v| {
                    if let V::Inst(u) = v {
                        uses[u as usize] += 1;
                    }
                });
            }
            if let Some(Term::CondBr(V::Inst(u), ..)) = blk.term {
                uses[u as usize] += 1;
            }
        }
        let mut work: Vec<usize> = (0..self.blocks.len()).rev().filter(|&b| reached[b]).collect();
        let mut gates = 0;
        while gates < MAX_GATES
            && let Some(b) = work.pop()
        {
            let Some(gate) = self.best_gate(b, &uses, &effects, least) else {
                continue;
            };
            // The selects read the condition; one branch does now.
            if let V::Inst(c) = gate.cond {
                uses[c as usize] = uses[c as usize] + 1 - gate.selects.len() as u32;
            }
            let (arm, join) = self.split_arm(b, gate);
            work.extend([join, arm, b]);
            gates += 1;
        }
        gates
    }

    /// The gate of block `b` whose arm costs the most.
    fn best_gate(&self, b: usize, uses: &[u32], effects: &[Effect], least: u32) -> Option<Gate> {
        let body = &self.blocks[b].body;
        self.blocks[b].term?;
        let mut best: Option<Gate> = None;
        let mut grouped = HashSet::new();
        for start in 0..body.len() {
            let Op::Select(cond @ V::Inst(_), ..) = self.insts[body[start] as usize].op else {
                continue;
            };
            if grouped.contains(&body[start]) {
                continue;
            }
            let (selects, end) = self.selects_on(body, start, cond);
            grouped.extend(selects.iter().copied());
            for when in [true, false] {
                if let Some(moved) = self.arm(&body[..end], &selects, when, uses, effects)
                    && worth(least, &moved)
                    && best.as_ref().is_none_or(|g| moved.cost > g.cost)
                {
                    best = Some(Gate { cond, when, selects: selects.clone(), end, cost: moved.cost, moved: moved.insts });
                }
            }
        }
        best
    }

    /// The selects on `cond` from `start` on that can all stand after the
    /// last of them (nothing up to there reads one), and the place after it.
    fn selects_on(&self, body: &[u32], start: usize, cond: V) -> (Vec<u32>, usize) {
        let mut selects = vec![body[start]];
        let mut end = start + 1;
        for (n, &i) in body.iter().enumerate().skip(start + 1).take(MAX_SCAN) {
            let op = &self.insts[i as usize].op;
            let mut reads_one = false;
            for_each_operand(op, |v| reads_one |= matches!(v, V::Inst(u) if selects.contains(&u)));
            if reads_one {
                break;
            }
            if matches!(op, Op::Select(c, ..) if *c == cond) {
                selects.push(i);
                end = n + 1;
            }
        }
        (selects, end)
    }

    /// The instructions of `body` that only the `when` side of `selects`
    /// reads and that may move to its end.
    fn arm(
        &self,
        body: &[u32],
        selects: &[u32],
        when: bool,
        uses: &[u32],
        effects: &[Effect],
    ) -> Option<Arm> {
        let mut read: HashMap<u32, u32> = HashMap::new();
        for &s in selects {
            let inst = &self.insts[s as usize];
            // What a join may hold.
            if !matches!(self.types[inst.ty.0 as usize], TypeDef::Int(_) | TypeDef::Float | TypeDef::Half) {
                return None;
            }
            let Op::Select(_, t, f) = inst.op else { return None };
            if let V::Inst(i) = if when { t } else { f } {
                *read.entry(i).or_default() += 1;
            }
        }
        let mut arm = Arm::default();
        let mut stored = false;
        for &i in body.iter().rev().take(MAX_SCAN) {
            let class = self.class(effects, i);
            stored |= class == Effect::Writes;
            // Every reader is in the arm already (the walk goes backwards).
            if read.get(&i) != Some(&uses[i as usize]) || (stored && class == Effect::Reads) {
                continue;
            }
            let Some(c) = self.arm_cost(i) else { continue };
            arm.cost += c;
            arm.textures += u32::from(c == TEXTURE);
            arm.reads += u32::from(class == Effect::Reads);
            arm.insts.push(i);
            for_each_operand(&self.insts[i as usize].op, |v| {
                if let V::Inst(u) = v {
                    *read.entry(u).or_default() += 1;
                }
            });
        }
        arm.insts.reverse();
        Some(arm)
    }

    /// What running `i` costs, about; `None`: it may not move (it has an
    /// effect, reads other lanes, takes a derivative, or is not known).
    fn arm_cost(&self, i: u32) -> Option<u32> {
        let (f, args) = match &self.insts[i as usize].op {
            Op::Bin(Bin::SDiv | Bin::UDiv | Bin::URem, ..) => return Some(2),
            Op::Bin(..) | Op::Cast(..) | Op::Cmp(..) | Op::Select(..) | Op::Extract(..) | Op::Gep(..) => {
                return Some(1);
            }
            Op::Load(_) => return Some(2),
            Op::Call(f, args) => (*f as usize, args),
            _ => return None,
        };
        let name = self.funcs[f].name.strip_prefix("dx.op.")?;
        Some(match name.split('.').next()? {
            // The level or the gradients are given: no implicit derivative.
            "textureLoad" | "sampleLevel" | "sampleGrad" | "sampleCmpLevelZero" | "textureGather"
            | "textureGatherCmp" => TEXTURE,
            "rawBufferLoad" | "bufferLoad" => 4,
            "cbufferLoadLegacy" | "dot2" | "dot3" | "dot4" => 2,
            // The opcode says which: 83 to 86 are the derivatives.
            "unary" => match self.int_k(*args.first()?)?.1 {
                83..=86 => return None,
                12..=25 => 2,
                _ => 1,
            },
            "createHandleFromBinding" | "createHandleFromHeap" | "annotateHandle" | "getDimensions"
            | "binary" | "tertiary" | "unaryBits" | "isSpecialFloat" | "legacyF16ToF32"
            | "legacyF32ToF16" => 1,
            _ => return None,
        })
    }

    /// Splits `b` after the gate's selects; returns the arm and the join.
    fn split_arm(&mut self, b: usize, gate: Gate) -> (usize, usize) {
        let (arm, join) = (self.new_block(), self.new_block());
        let mut body = std::mem::take(&mut self.blocks[b].body);
        self.blocks[join].body = body.split_off(gate.end);
        let gone: HashSet<u32> = gate.moved.iter().chain(&gate.selects).copied().collect();
        body.retain(|i| !gone.contains(i));
        self.blocks[b].body = body;
        self.blocks[arm].body = gate.moved;
        self.blocks[arm].term = Some(Term::Br(join));
        let term = self.blocks[b].term.take();
        // `join` ends as `b` did: the joins behind it name it now.
        let mut after = successors(term).to_vec();
        after.dedup();
        for s in after {
            for n in 0..self.blocks[s].phis.len() {
                let p = self.blocks[s].phis[n] as usize;
                if let Op::Phi(incoming) = &mut self.insts[p].op {
                    incoming.iter_mut().filter(|x| x.1 == b).for_each(|x| x.1 = join);
                }
            }
        }
        self.blocks[join].term = term;
        let (yes, no) = if gate.when { (arm, join) } else { (join, arm) };
        self.blocks[b].term = Some(Term::CondBr(gate.cond, yes, no));
        for &s in &gate.selects {
            if let Op::Select(_, t, f) = self.insts[s as usize].op {
                let (taken, other) = if gate.when { (t, f) } else { (f, t) };
                self.insts[s as usize].op = Op::Phi(vec![(taken, arm), (other, b)]);
            }
        }
        self.blocks[join].phis = gate.selects;
        (arm, join)
    }
}

/// [`Module::arm_cost`] of a texture read.
const TEXTURE: u32 = 10;
