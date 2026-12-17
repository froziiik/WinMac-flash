//! Query heaps and Metal occlusion query tracking.
//!
//! Each query heap keeps one atomic 64-bit answer per query ([`Answers`]).
//! On the native Metal backend, occlusion queries run as segmented visibility
//! intervals ([`MetalQueries`]): at every `BeginQuery` or `EndQuery` the active
//! visibility segment ends and, if any title queries remain open, a new segment
//! begins on a fresh 8-byte visibility buffer slot. Each segment's sample count
//! is added to every title query open during that segment when the GPU batch
//! lands, and `ResolveQueryData` copies the landed answers into the title's
//! buffer.
#![allow(clippy::not_unsafe_ptr_arg_deref)]

use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::object::{self, E_INVALIDARG, HRESULT, Iid, Object, QUERY_HEAP, Table, This, guid};
use crate::queue::Written;
use crate::resource::PAGEABLE_IIDS;

/// D3D12 query types.
pub(crate) const OCCLUSION: u32 = 0;
pub(crate) const BINARY_OCCLUSION: u32 = 1;
/// D3D12 occlusion heap type (`D3D12_QUERY_HEAP_TYPE_OCCLUSION`).
const HEAP_OCCLUSION: u32 = 0;

/// Fallback answer for an occlusion query the GPU could not count: a million
/// samples (visible to every test).
pub(crate) const OLD: u64 = 1 << 20;

/// Maximum title occlusion queries open concurrently on a single command list;
/// any `BeginQuery` beyond this falls back to [`OLD`].
const OPEN_MOST: usize = 64;

const HEAP_IIDS: [Iid; 4] = [
    guid(
        0x0d9658ae,
        0xed45,
        0x469e,
        [0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4],
    ),
    PAGEABLE_IIDS[0],
    PAGEABLE_IIDS[1],
    PAGEABLE_IIDS[2],
];

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub(crate) struct Desc {
    kind: u32,
    count: u32,
    nodes: u32,
}

/// Per-heap query answers, one 64-bit count per query slot. Held by the heap
/// and by every Metal segment whose deferred writes reference it.
pub(crate) struct Answers {
    words: Box<[AtomicU64]>,
}

impl Answers {
    fn new(count: u32) -> Self {
        let words = (0..count).map(|_| AtomicU64::new(OLD)).collect();
        Self { words }
    }

    pub(crate) fn answer(&self, index: u32) -> usize {
        std::ptr::from_ref(&self.words[index as usize]) as usize
    }
}

#[repr(C)]
struct Heap {
    object: Object,
    desc: Desc,
    answers: Arc<Answers>,
}

/// Returns our query heap behind `this`, if it is one.
fn heap<'a>(this: This) -> Option<&'a Heap> {
    if this.is_null() {
        return None;
    }
    // SAFETY: the title passes an object of ours; its vtable identifies it.
    let ours = unsafe { &*this }.table() == FUNCTIONS.0.as_ptr();
    // SAFETY: confirmed to be a `Heap`.
    ours.then(|| unsafe { &*this.cast::<Heap>() })
}

/// Returns the occlusion heap's [`Answers`] if `this` is an occlusion heap and
/// `index` is within bounds.
pub(crate) fn occlusion(this: This, index: u32) -> Option<Arc<Answers>> {
    let h = heap(this).filter(|h| h.desc.kind == HEAP_OCCLUSION)?;
    (index < h.desc.count).then(|| h.answers.clone())
}

/// Returns the heap's [`Answers`] and per-slot answer addresses for a
/// `ResolveQueryData(heap, kind, first, count)` of an occlusion query type.
pub(crate) fn resolved(this: This, kind: u32, first: u32, count: u32) -> Option<(Arc<Answers>, Vec<usize>)> {
    if kind != OCCLUSION && kind != BINARY_OCCLUSION {
        return None;
    }
    let h = heap(this).filter(|h| h.desc.kind == HEAP_OCCLUSION)?;
    let end = first.saturating_add(count).min(h.desc.count);
    let addrs = (first..end).map(|i| h.answers.answer(i)).collect();
    Some((h.answers.clone(), addrs))
}

/// Loads a completed query answer from `at` (an address inside a held [`Answers`]).
pub(crate) fn landed(at: usize) -> u64 {
    // SAFETY: `at` points to an `AtomicU64` in an `Answers` held by the resolving segment.
    unsafe { &*(at as *const AtomicU64) }.load(Ordering::Relaxed)
}

/// Device method.
pub(crate) extern "system" fn create(
    _: This,
    desc: *const Desc,
    iid: *const Iid,
    out: *mut This,
) -> HRESULT {
    // SAFETY: the title passes a description (null is tolerated).
    let Some(&desc) = (unsafe { desc.as_ref() }) else {
        return E_INVALIDARG;
    };
    tracing::debug!(?desc, "query heap");
    let heap = Box::new(Heap {
        object: Object::new(&FUNCTIONS),
        desc,
        answers: Arc::new(Answers::new(desc.count)),
    });
    object::hand_out(QUERY_HEAP, heap, iid, &HEAP_IIDS, out)
}

extern "system" fn query(this: This, iid: *const Iid, out: *mut This) -> HRESULT {
    object::answer(
        QUERY_HEAP,
        iid,
        object::is(iid, &HEAP_IIDS).then_some(this),
        out,
    )
}
extern "system" fn release(this: This) -> u32 {
    object::release_boxed::<Heap>(this)
}

/// IUnknown 3, object 4, device child 1.
static FUNCTIONS: Table<24> = {
    let mut f = object::d3d12_object(object::missing_table::<QUERY_HEAP, 24>());
    f[0] = query as *const ();
    f[2] = release as *const ();
    f[7] = object::parent_device as *const (); // 0x38
    Table(f)
};

/// A title occlusion query currently open on a Metal command list.
struct OpenQuery {
    answers: Arc<Answers>,
    index: u32,
    binary: bool,
    draws: u64,
    recorded: u64,
    /// CPU pointers to the 8-byte visibility buffer slots accumulated for this
    /// query in the current segment.
    slots: Vec<usize>,
    /// Begun in this segment (its `Own(0)` reset has not been flushed yet).
    fresh: bool,
    /// A visibility slot could not be allocated for one of its segments.
    lost: bool,
}

/// Segmented occlusion query state for a Metal command list recording.
#[derive(Default)]
pub(crate) struct MetalQueries {
    open: Vec<OpenQuery>,
    /// CPU pointer to the 8-byte visibility slot of the active render-pass segment.
    active_slot: Option<usize>,
    /// Metal buffer handle of the active visibility segment.
    active_buf: u64,
}

fn hold_answers(held: &mut Vec<Arc<Answers>>, answers: &Arc<Answers>) {
    if !held.iter().any(|a| Arc::ptr_eq(a, answers)) {
        held.push(answers.clone());
    }
}

impl MetalQueries {
    pub(crate) fn has_open(&self) -> bool {
        !self.open.is_empty()
    }

    pub(crate) fn has_active(&self) -> bool {
        self.active_slot.is_some()
    }

    /// Visibility mode for the current set of open queries: `1` (boolean) if
    /// all open queries are binary, otherwise `2` (counting).
    pub(crate) fn active_mode(&self) -> u64 {
        if self.open.iter().all(|o| o.binary) { 1 } else { 2 }
    }

    /// Ends the active render-pass visibility segment, attaching its slot to
    /// every currently open query. Returns `true` if a segment was active.
    pub(crate) fn end_segment(&mut self) -> bool {
        let Some(ptr) = self.active_slot.take() else {
            return false;
        };
        self.active_buf = 0;
        for o in &mut self.open {
            o.slots.push(ptr);
        }
        true
    }

    /// Begins a new visibility segment for all currently open queries using
    /// `slot = Some((buf_handle, byte_offset, cpu_ptr))`. Returns
    /// `Some((mode, buf_handle, byte_offset))` to emit into the Metal stream.
    pub(crate) fn begin_segment(&mut self, slot: Option<(u64, u64, usize)>) -> Option<(u64, u64, u64)> {
        if self.open.is_empty() {
            return None;
        }
        let Some((buf, off, ptr)) = slot else {
            for o in &mut self.open {
                o.lost = true;
            }
            return None;
        };
        self.active_slot = Some(ptr);
        self.active_buf = buf;
        Some((self.active_mode(), buf, off))
    }

    /// Records `BeginQuery(answers, index, binary)`. Returns `true` if an
    /// active render-pass segment was ended (caller should emit visibility off).
    pub(crate) fn begin(
        &mut self,
        answers: Arc<Answers>,
        index: u32,
        binary: bool,
        after: &mut Vec<(u64, Written, usize)>,
        held: &mut Vec<Arc<Answers>>,
    ) -> bool {
        hold_answers(held, &answers);
        let ended = self.end_segment();
        if let Some(at) = self.open.iter().position(|o| Arc::ptr_eq(&o.answers, &answers) && o.index == index) {
            self.open.remove(at);
        }
        if self.open.len() >= OPEN_MOST {
            after.push((answers.answer(index) as u64, Written::Own(OLD), 8));
            return ended;
        }
        self.open.push(OpenQuery {
            answers,
            index,
            binary,
            draws: 0,
            recorded: 0,
            slots: Vec::new(),
            fresh: true,
            lost: false,
        });
        ended
    }

    /// Records `EndQuery(answers, index)`. Returns `true` if an active
    /// render-pass segment was ended (caller should emit visibility off).
    pub(crate) fn end(
        &mut self,
        answers: Arc<Answers>,
        index: u32,
        after: &mut Vec<(u64, Written, usize)>,
        held: &mut Vec<Arc<Answers>>,
    ) -> bool {
        hold_answers(held, &answers);
        let Some(at) = self.open.iter().position(|o| Arc::ptr_eq(&o.answers, &answers) && o.index == index) else {
            after.push((answers.answer(index) as u64, Written::Own(OLD), 8));
            return false;
        };
        let ended = self.end_segment();
        let mut o = self.open.remove(at);
        Self::flush_query(&mut o, after);
        if o.lost || (o.draws > 0 && o.recorded == 0) {
            after.push((o.answers.answer(o.index) as u64, Written::Own(OLD), 8));
        }
        ended
    }

    fn flush_query(o: &mut OpenQuery, after: &mut Vec<(u64, Written, usize)>) {
        let at = o.answers.answer(o.index) as u64;
        if std::mem::take(&mut o.fresh) {
            after.push((at, Written::Own(0), 8));
        }
        for ptr in o.slots.drain(..) {
            after.push((at, Written::Add(ptr), 8));
        }
    }

    /// Notes a title draw while queries are open (`ran`: whether it reached Metal).
    pub(crate) fn note_draw(&mut self, ran: bool) {
        for o in &mut self.open {
            o.draws += 1;
            o.recorded += u64::from(ran);
        }
    }

    /// Hands over open queries across a mid-list segment cut (`wait32`/`wait64`):
    /// flushes their segments accumulated so far into `after`, leaving them open
    /// for the next segment.
    pub(crate) fn hand_over(&mut self, after: &mut Vec<(u64, Written, usize)>, held: &mut Vec<Arc<Answers>>) {
        let _ = self.end_segment();
        for o in &mut self.open {
            hold_answers(held, &o.answers);
            Self::flush_query(o, after);
        }
    }

    /// Final list close: any queries still open receive the fallback [`OLD`] answer.
    pub(crate) fn close(&mut self, after: &mut Vec<(u64, Written, usize)>, held: &mut Vec<Arc<Answers>>) {
        let _ = self.end_segment();
        for o in self.open.drain(..) {
            hold_answers(held, &o.answers);
            after.push((o.answers.answer(o.index) as u64, Written::Own(OLD), 8));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::object::{E_NOINTERFACE, E_POINTER, S_FALSE, S_OK, slot};

    #[test]
    fn null_descriptions_are_rejected() {
        let mut heap = std::ptr::null();
        assert_eq!(
            create(std::ptr::null(), std::ptr::null(), &HEAP_IIDS[0], &mut heap),
            E_INVALIDARG
        );
        assert!(heap.is_null());
        // The description is checked first: a probe with no room for the
        // heap fails on it rather than answering S_FALSE.
        assert_eq!(
            create(
                std::ptr::null(),
                std::ptr::null(),
                &HEAP_IIDS[0],
                std::ptr::null_mut()
            ),
            E_INVALIDARG
        );
    }

    #[test]
    fn creation_without_an_out_pointer_only_probes() {
        let desc = Desc {
            kind: 1, // timestamps
            count: 64,
            nodes: 0,
        };
        // A known interface with no out pointer asks whether creation would
        // succeed; the heap is dropped instead of handed out.
        assert_eq!(
            create(std::ptr::null(), &desc, &HEAP_IIDS[0], std::ptr::null_mut()),
            S_FALSE
        );
        // A null interface id is tolerated: no interface, no heap.
        let mut heap = std::ptr::null();
        assert_eq!(
            create(std::ptr::null(), &desc, std::ptr::null(), &mut heap),
            E_NOINTERFACE
        );
        assert!(heap.is_null());
    }

    #[test]
    fn heaps_answer_their_interfaces_and_count_references() {
        let desc = Desc {
            kind: 0, // occlusion
            count: 8,
            nodes: 0,
        };
        let null = std::ptr::null();
        let mut heap = null;
        assert_eq!(create(null, &desc, &HEAP_IIDS[0], &mut heap), S_OK);
        assert!(!heap.is_null());
        let query = slot::<extern "system" fn(This, *const Iid, *mut This) -> HRESULT>(heap, 0x0);
        // Every interface the heap answers to hands out the same object.
        for iid in &HEAP_IIDS {
            let mut out = null;
            assert_eq!(query(heap, iid, &mut out), S_OK);
            assert_eq!(out as usize, heap as usize);
        }
        // An unknown interface writes null behind and reports it missing.
        let unknown = [0u8; 16];
        let mut out = heap;
        assert_eq!(query(heap, &unknown, &mut out), E_NOINTERFACE);
        assert!(out.is_null());
        // A null interface id is tolerated rather than matched.
        let mut out = heap;
        assert_eq!(query(heap, std::ptr::null(), &mut out), E_NOINTERFACE);
        assert!(out.is_null());
        // No room for the answer is a pointer error.
        assert_eq!(query(heap, &unknown, std::ptr::null_mut()), E_POINTER);
        // References: one from creation, four from the queries, one added;
        // each release hands back what is left, the last frees the heap.
        assert_eq!(slot::<extern "system" fn(This) -> u32>(heap, 0x8)(heap), 6);
        let release = slot::<extern "system" fn(This) -> u32>(heap, 0x10);
        for left in [5, 4, 3, 2, 1, 0] {
            assert_eq!(release(heap), left);
        }
    }

    #[test]
    fn nested_occlusion_queries_sum_disjoint_segments() {
        let answers = Arc::new(Answers::new(4));
        let mut q = MetalQueries::default();
        let mut after = Vec::new();
        let mut held = Vec::new();
        let mut vis = [0u64; 4];

        // Begin Q0, start segment 0 (vis[0] = 10 samples).
        assert!(!q.begin(answers.clone(), 0, false, &mut after, &mut held));
        assert_eq!(q.begin_segment(Some((1, 0, &raw const vis[0] as usize))), Some((2, 1, 0)));
        q.note_draw(true);

        // Nest Q1 (binary) inside Q0: segment 0 ends, segment 1 starts in counting mode (2)
        // because Q0 needs exact sample counts.
        assert!(q.begin(answers.clone(), 1, true, &mut after, &mut held));
        assert_eq!(q.begin_segment(Some((1, 8, &raw const vis[1] as usize))), Some((2, 1, 8)));
        q.note_draw(true);

        // End Q1: segment 1 ends, segment 2 starts for Q0.
        assert!(q.end(answers.clone(), 1, &mut after, &mut held));
        assert_eq!(q.begin_segment(Some((1, 16, &raw const vis[2] as usize))), Some((2, 1, 16)));
        q.note_draw(true);

        // End Q0: segment 2 ends.
        assert!(q.end(answers.clone(), 0, &mut after, &mut held));
        assert!(!q.has_open());

        // Simulate GPU writing visibility results, then deferred writes landing.
        vis[0] = 10;
        vis[1] = 25;
        vis[2] = 7;
        std::hint::black_box(&vis);
        for (addr, what, bytes) in after {
            what.write(addr as *mut u8, bytes);
        }

        assert_eq!(landed(answers.answer(0)), 42);
        assert_eq!(landed(answers.answer(1)), 25);
        // Binary resolution of Q1 yields 1 (non-zero).
        let mut dst = 0u64;
        Written::BinaryAnswer(answers.answer(1)).write((&raw mut dst).cast(), 8);
        assert_eq!(dst, 1);
    }

    #[test]
    fn binary_only_query_uses_boolean_mode_and_resolves_zero_or_one() {
        let answers = Arc::new(Answers::new(2));
        let mut q = MetalQueries::default();
        let mut after = Vec::new();
        let mut held = Vec::new();
        let mut vis = [0u64; 2];

        q.begin(answers.clone(), 0, true, &mut after, &mut held);
        assert_eq!(q.begin_segment(Some((1, 0, &raw const vis[0] as usize))), Some((1, 1, 0)));
        q.note_draw(true);
        q.end(answers.clone(), 0, &mut after, &mut held);

        vis[0] = 0;
        std::hint::black_box(&vis);
        for (addr, what, bytes) in after {
            what.write(addr as *mut u8, bytes);
        }
        let mut dst = 99u64;
        Written::BinaryAnswer(answers.answer(0)).write((&raw mut dst).cast(), 8);
        assert_eq!(dst, 0);
    }

    #[test]
    fn hand_over_across_segment_cut_preserves_open_query_sum() {
        let answers = Arc::new(Answers::new(2));
        let mut q = MetalQueries::default();
        let mut after1 = Vec::new();
        let mut after2 = Vec::new();
        let mut held1 = Vec::new();
        let mut held2 = Vec::new();
        let mut vis = [0u64; 2];

        q.begin(answers.clone(), 0, false, &mut after1, &mut held1);
        q.begin_segment(Some((1, 0, &raw const vis[0] as usize)));
        q.note_draw(true);
        q.hand_over(&mut after1, &mut held1);
        assert!(q.has_open());

        // Segment 2 continues the same open query.
        q.begin_segment(Some((2, 0, &raw const vis[1] as usize)));
        q.note_draw(true);
        q.end(answers.clone(), 0, &mut after2, &mut held2);

        vis[0] = 12;
        vis[1] = 30;
        std::hint::black_box(&vis);
        for (addr, what, bytes) in after1.into_iter().chain(after2) {
            what.write(addr as *mut u8, bytes);
        }
        assert_eq!(landed(answers.answer(0)), 42);
    }

    #[test]
    fn dropped_draws_or_unclosed_query_falls_back_to_visible() {
        let answers = Arc::new(Answers::new(2));
        let mut q = MetalQueries::default();
        let mut after = Vec::new();
        let mut held = Vec::new();
        let vis = [0u64; 1];

        // Q0 has a draw that was dropped (not recorded on Metal) -> OLD.
        q.begin(answers.clone(), 0, false, &mut after, &mut held);
        q.begin_segment(Some((1, 0, &raw const vis[0] as usize)));
        q.note_draw(false);
        q.end(answers.clone(), 0, &mut after, &mut held);

        // Q1 is left open when the list closes -> OLD.
        q.begin(answers.clone(), 1, false, &mut after, &mut held);
        q.close(&mut after, &mut held);

        for (addr, what, bytes) in after {
            what.write(addr as *mut u8, bytes);
        }
        assert_eq!(landed(answers.answer(0)), OLD);
        assert_eq!(landed(answers.answer(1)), OLD);
    }
}
