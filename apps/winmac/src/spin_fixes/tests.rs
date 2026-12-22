use super::*;

#[test]
fn the_switch_is_off_unless_asked_for() {
    for on in ["1", "on", "true", " yes "] {
        assert!(asked(Some(on)));
    }
    for off in [None, Some(""), Some("0"), Some("off"), Some("2")] {
        assert!(!asked(off));
    }
}

#[test]
fn the_new_code_jumps_where_the_old_did() {
    // A short jump's target, from the offset of its displacement.
    let to = |code: &[u8], at: usize| (at + 1).wrapping_add_signed(code[at] as i8 as isize);
    // Out of rounds; taken (the slow wait is at 21h, the count's store at 55h); the loop.
    assert_eq!((to(&LOCK_SPIN_OLD, 3), to(&LOCK_SPIN_NEW, 3)), (0x21, 0x21));
    assert_eq!((to(&LOCK_SPIN_OLD, 0x17), to(&LOCK_SPIN_NEW, 0x1A)), (0x55, 0x55));
    assert_eq!((to(&LOCK_SPIN_OLD, 0x20), to(&LOCK_SPIN_NEW, 0x20)), (0x0E, 0x0C));
    assert_eq!(to(&LOCK_SPIN_NEW, 0x13), 0x1B);

    assert_eq!(JOB_POP_OLD[..0x27], JOB_POP_NEW[..0x27]);
    assert_eq!(JOB_POP_OLD[0x28..0x3C], JOB_POP_NEW[0x28..0x3C]);
    assert_eq!((to(&JOB_POP_OLD, 0x1B), to(&JOB_POP_NEW, 0x1B)), (0x3C, 0x3C));
    assert_eq!((to(&JOB_POP_OLD, 0x27), to(&JOB_POP_NEW, 0x27)), (0x03, 0x42));
    assert_eq!((to(&JOB_POP_NEW, 0x3D), to(&JOB_POP_NEW, 0x41), to(&JOB_POP_NEW, 0x45)), (0x46, 0x00, 0x03));
    assert!(JOB_POP_NEW[0x49..].iter().all(|&b| b == 0xCC));
}

#[test]
fn the_allocators_tables_lie_together() {
    let at = FRAME_ALLOC_TABLES.map(|(at, lea)| lea_target(at, &lea));
    assert_eq!(at, [0x620_85C0, 0x77A_E2A0, 0x77A_E310, 0x77A_E1D0, 0x77A_E340]);
}

#[test]
fn the_common_alignment_is_the_least_common_multiple() {
    fn gcd(a: u64, b: u64) -> u64 {
        if b == 0 { a } else { gcd(b, a % b) }
    }
    for class in [0x10u64, 0x20, 0x30, 0x40, 0x80] {
        for caller in (0..=24).map(|n| 1u64 << n) {
            assert_eq!(common_alignment(class, caller), Some(class * caller / gcd(class, caller)), "{class:#x} {caller:#x}");
        }
        // Left to the title.
        for caller in [0, 3, 0x30, 1 << 25, u64::MAX] {
            assert_eq!(common_alignment(class, caller), None);
        }
    }
    assert_eq!((common_alignment(0, 16), common_alignment(0x18, 16)), (None, None));
}

/// The title's arithmetic, instruction by instruction, with its `div`s:
/// the offset and the next state word, or `None` where it stops.
fn titles(seen: u64, size: u32, from_top: bool, delta: u64, align: u64) -> Option<(u32, u64)> {
    let (bottom, top) = (seen as u32, (seen >> 32) as u32);
    if from_top {
        let off = u64::from(top.wrapping_sub(size) & 0xFFFF_FF80);
        let at = off.wrapping_sub(delta.wrapping_add(off) % align);
        (bottom as i32 <= at as i32).then_some((at as u32, at << 32 | bottom as i32 as u64))
    } else {
        let off = u64::from(bottom);
        let sum = delta.wrapping_add(off);
        let at = if sum % align == 0 {
            off
        } else {
            align.wrapping_add(off).wrapping_sub(1).wrapping_sub(align.wrapping_add(sum).wrapping_sub(1) % align)
        };
        let end = (at as u32).wrapping_add(size);
        (end as i32 <= top as i32).then_some((at as u32, end as i32 as u64 | seen & 0xFFFF_FFFF_0000_0000))
    }
}

#[test]
fn an_allocation_lands_where_the_titles_does() {
    let mut x = 0x9E37_79B9_7F4A_7C15u64;
    let mut next = || {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        x
    };
    let (mut placed, mut refused) = (0, 0);
    for _ in 0..200_000 {
        let top = next() as u32 & 0x03FF_FFFF;
        let bottom = (next() as u32) % (top + 1);
        let seen = u64::from(top) << 32 | u64::from(bottom);
        let size = next() as u32 & [0xFF, 0xFFFF, 0x00FF_FFFF][(next() % 3) as usize];
        let class = [0x10, 0x20, 0x30, 0x40][(next() % 4) as usize];
        let align = common_alignment(class, 1 << (next() % 13)).unwrap();
        let delta = 0x7FF0_0000_0000 + (next() & 0xFFFF_FFF0);
        let from_top = next() & 1 == 1;
        let state = AtomicU64::new(seen);
        match take(&state, size, from_top, delta, align) {
            Some(at) => {
                placed += 1;
                assert_eq!(Some((at, state.into_inner())), titles(seen, size, from_top, delta, align));
                assert_eq!((delta + u64::from(at)) % align, 0);
            }
            None => {
                refused += 1;
                assert_eq!(state.into_inner(), seen, "a refusal writes nothing");
                // The title may stop there too, or take a wrapped offset: its own code decides.
            }
        }
    }
    assert!(placed > 50_000 && refused > 1_000, "{placed} placed, {refused} refused");
}

#[test]
fn what_does_not_fit_is_left_to_the_title() {
    let state = AtomicU64::new(0x1000 << 32);
    assert_eq!(take(&state, 0x1000, false, 0, 0x10), Some(0), "the last byte is used");
    assert_eq!(take(&state, 1, false, 0, 0x10), None);
    assert_eq!(state.load(Ordering::Relaxed), 0x1000 << 32 | 0x1000);
    for seen in [0x8000_0000u64 << 32, 0x10 << 32 | 0x20, u64::MAX] {
        let state = AtomicU64::new(seen);
        for size in [0, 0x10, 0x8000_0000, u32::MAX] {
            assert_eq!((take(&state, size, false, 0, 0x10), take(&state, size, true, 0, 0x10)), (None, None));
        }
        assert_eq!(state.into_inner(), seen);
    }
}

#[test]
fn threads_never_share_a_block() {
    let state = AtomicU64::new(0x10_0000 << 32);
    let mut all: Vec<u32> = std::thread::scope(|s| {
        let threads: Vec<_> = (0..4)
            .map(|n| {
                let state = &state;
                s.spawn(move || (0..1000).filter_map(|_| take(state, 0x30, n % 2 == 1, 0, 0x10)).collect::<Vec<_>>())
            })
            .collect();
        threads.into_iter().flat_map(|t| t.join().unwrap()).collect()
    });
    all.sort_unstable();
    assert_eq!(all.len(), 4000);
    assert!(all.windows(2).all(|two| two[0] + 0x30 <= two[1]));
}

/// The patched bytes themselves, run.
#[cfg(all(windows, target_arch = "x86_64"))]
mod run {
    use super::*;
    use std::sync::atomic::AtomicU32;

    unsafe extern "system" {
        fn VirtualAlloc(at: usize, len: usize, kind: u32, protect: u32) -> *mut u8;
    }

    /// `pieces` at their offsets in executable memory of our own (never freed).
    fn code(pieces: &[(usize, &[u8])]) -> usize {
        // SAFETY: a fresh page (commit and reserve, execute-read-write), written inside its 4 KiB.
        unsafe {
            let page = VirtualAlloc(0, 0x1000, 0x3000, 0x40);
            assert!(!page.is_null());
            page.write_bytes(0xCC, 0x1000);
            for (at, bytes) in pieces {
                assert!(at + bytes.len() <= 0x1000);
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), page.add(*at), bytes.len());
            }
            page as usize
        }
    }

    const FREE: u64 = 0xFFFF_FFFF_0000_0000;
    const HELD: u64 = 9 << 32 | 1;
    const MINE: u64 = 7 << 32 | 1;

    /// The new spin phase, with code that answers 1 at the slow wait and 2 where the lock is taken.
    fn spin_phase() -> usize {
        code(&[(0, &LOCK_SPIN_NEW), (0x21, &[0xB8, 1, 0, 0, 0, 0xC3]), (0x55, &[0xB8, 2, 0, 0, 0, 0xC3])])
    }

    /// Which way the phase left (1 slow, 2 taken) and the rounds left then.
    fn spin(phase: usize, lock: &AtomicU64, rounds: u32) -> (u64, u32) {
        let (way, left): (u64, u64);
        // SAFETY: the phase changes rax, r14, ebp and the flags, and returns; rbp is put back.
        unsafe {
            std::arch::asm!(
                "push rbp", "mov ebp, {rounds:e}", "call {phase}", "mov {left}, rbp", "pop rbp",
                phase = in(reg) phase, rounds = in(reg) rounds, left = out(reg) left,
                in("rsi") lock.as_ptr(), in("r15") MINE, out("rax") way, out("r14") _,
            );
        }
        (way, left as u32)
    }

    #[test]
    fn a_free_lock_is_taken_and_a_held_one_is_not_written() {
        let phase = spin_phase();
        let lock = AtomicU64::new(FREE);
        assert_eq!(spin(phase, &lock, 1000), (2, 1000));
        assert_eq!(lock.load(Ordering::Relaxed), MINE);
        lock.store(FREE, Ordering::Relaxed);
        assert_eq!(spin(phase, &lock, 0), (1, 0), "no rounds: the slow wait");
        assert_eq!(lock.load(Ordering::Relaxed), FREE);
        lock.store(HELD, Ordering::Relaxed);
        for rounds in [1, 1000] {
            assert_eq!(spin(phase, &lock, rounds), (1, 0));
            assert_eq!(lock.load(Ordering::Relaxed), HELD);
        }
    }

    #[test]
    fn the_lock_keeps_threads_apart() {
        let phase = spin_phase();
        let (lock, count) = (AtomicU64::new(FREE), AtomicU64::new(0));
        std::thread::scope(|s| {
            for _ in 0..4 {
                s.spawn(|| {
                    for _ in 0..5000 {
                        while spin(phase, &lock, 1000).0 != 2 {
                            std::thread::yield_now();
                        }
                        // Not one atomic step: two threads inside would lose a count.
                        count.store(count.load(Ordering::Relaxed) + 1, Ordering::Relaxed);
                        lock.store(FREE, Ordering::Release);
                    }
                });
            }
        });
        assert_eq!(count.into_inner(), 20_000);
    }

    /// The queue as the title lays it out: the pop's position at 4, the slots' turns from 8, the
    /// items from 2008h.
    struct Queue(Vec<AtomicU64>);

    impl Queue {
        fn new() -> Self {
            let queue = Self((0..0x2008 / 8 + 2048).map(|_| AtomicU64::new(0)).collect());
            (0..2048).for_each(|i| queue.word(8 + i * 4).store(i as u32, Ordering::Relaxed));
            queue
        }

        fn word(&self, at: usize) -> &AtomicU32 {
            // SAFETY: inside the queue, aligned to four.
            unsafe { AtomicU32::from_ptr(self.0.as_ptr().cast::<u8>().add(at) as *mut u32) }
        }

        fn push(&self, position: u32, item: u64) {
            let slot = position as usize % 2048;
            self.0[0x2008 / 8 + slot].store(item, Ordering::Relaxed);
            self.word(8 + slot * 4).store(position + 1, Ordering::Release);
        }
    }

    type Pop = unsafe extern "system" fn(*const AtomicU64) -> u64;

    #[test]
    fn the_new_pop_answers_as_the_old() {
        let at = code(&[(0, &JOB_POP_OLD), (0x100, &JOB_POP_NEW)]);
        // SAFETY: the pop's signature, over queues laid out as it reads them.
        let [old, new] = [at, at + 0x100].map(|at| unsafe { std::mem::transmute::<usize, Pop>(at) });
        let (a, b) = (Queue::new(), Queue::new());
        let mut position = 0;
        for round in 0..3000u64 {
            for _ in 0..round % 5 {
                a.push(position, round + 1);
                b.push(position, round + 1);
                position += 1;
            }
            for _ in 0..=round % 3 {
                // SAFETY: as above.
                unsafe { assert_eq!(old(a.0.as_ptr()), new(b.0.as_ptr()), "round {round}") };
            }
        }
        assert_eq!(a.word(4).load(Ordering::Relaxed), b.word(4).load(Ordering::Relaxed));
    }

    #[test]
    fn threads_pop_every_item_once() {
        let at = code(&[(0, &JOB_POP_NEW)]);
        // SAFETY: as above.
        let pop = unsafe { std::mem::transmute::<usize, Pop>(at) };
        let queue = Queue::new();
        (0..2000).for_each(|n| queue.push(n, u64::from(n) + 1));
        let mut all: Vec<u64> = std::thread::scope(|s| {
            let queue = &queue;
            let threads: Vec<_> = (0..4)
                .map(|_| {
                    s.spawn(move || {
                        // SAFETY: as above.
                        let one = || Some(unsafe { pop(queue.0.as_ptr()) }).filter(|&item| item != 0);
                        std::iter::from_fn(one).collect::<Vec<_>>()
                    })
                })
                .collect();
            threads.into_iter().flat_map(|t| t.join().unwrap()).collect()
        });
        all.sort_unstable();
        assert_eq!(all, (1..=2000).collect::<Vec<_>>());
    }
}
