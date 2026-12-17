//! Native Metal compute-shader GPU detiling of addressable, non-XOR 2D
//! block-compressed mips (`WINMAC_GPU_DETILE=1`, wave batching controlled by
//! `WINMAC_BATCH_DETILE`, default on).

use std::sync::OnceLock;
use winmac_formats::texture::{Dimension, Layout, Swizzle};

/// Whether GPU detiling is enabled (`WINMAC_GPU_DETILE=1`, opt-in so GPU-bound
/// scenes stay on CPU detile bands unless requested).
pub(crate) fn enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| crate::switch::on("WINMAC_GPU_DETILE"))
}

/// Whether consecutive GPU detile dispatches in an upload wave are batched
/// ahead of texture uploads (`WINMAC_BATCH_DETILE`, on by default; `=0` disables).
pub(crate) fn batch_enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| {
        !matches!(
            std::env::var("WINMAC_BATCH_DETILE")
                .ok()
                .as_deref()
                .map(str::trim),
            Some("0" | "off" | "OFF" | "false" | "FALSE" | "no" | "NO")
        )
    })
}

/// Returns true iff `(layout, mip)` can be detiled by the `detile_bc` Metal
/// compute kernel. Unsupported layouts fall back to CPU detiling.
pub(crate) fn supports(layout: &Layout, mip: u32) -> bool {
    let d = &layout.desc;
    let Some(m) = layout.mips.get(mip as usize) else {
        return false;
    };
    d.dimension == Dimension::Tex2d
        && d.depth == 1
        && !layout.thick
        && d.samples == 1
        && d.block == 4
        && matches!(d.element_bytes, 8 | 16)
        && d.swizzle != Swizzle::LINEAR
        && !d.swizzle.xor()
        && layout.addressable()
        && m.tail.is_none()
        && u64::from(m.width) * u64::from(m.height) * u64::from(d.element_bytes) >= 64 * 1024
        && u64::from(m.pitch) * u64::from(m.rows) * u64::from(d.element_bytes) >= 64 * 1024
}

/// Computes the 24-dword `DetileParams` constant block for `(layout, mip)` and
/// `row_pitch`, or `None` if unsupported.
pub(crate) fn parameters(layout: &Layout, mip: u32, row_pitch: u32) -> Option<[u32; 24]> {
    if !supports(layout, mip) {
        return None;
    }
    let m = &layout.mips[mip as usize];
    let base = layout.offset(mip, 0, 0, 0).ok()?;
    let mut params = [0u32; 24];
    params[..8].copy_from_slice(&[
        m.width,
        m.height,
        row_pitch,
        layout.desc.element_bytes,
        layout.block[0].trailing_zeros(),
        layout.block[1].trailing_zeros(),
        m.pitch / layout.block[0],
        layout.alignment.try_into().ok()?,
    ]);
    for bit in 0..8 {
        let x = 1 << bit;
        if x < m.width.min(layout.block[0]) {
            params[8 + bit] = (layout.offset(mip, x, 0, 0).ok()? - base).try_into().ok()?;
        }
        if x < m.height.min(layout.block[1]) {
            params[16 + bit] = (layout.offset(mip, 0, x, 0).ok()? - base).try_into().ok()?;
        }
    }
    Some(params)
}

#[cfg(test)]
mod tests {
    use super::*;
    use winmac_formats::texture::Desc;

    /// Reference CPU simulation of the `detile_bc` Metal compute kernel.
    fn sim_detile_bc(tiled: &[u8], out: &mut [u8], p: &[u32; 24]) {
        let (width, height, row_pitch, bpe) = (p[0], p[1], p[2], p[3]);
        let (bw_log2, bh_log2, bpr, block_bytes) = (p[4], p[5], p[6], p[7]);
        for y in 0..height {
            for x in 0..width {
                let mut src = (((y >> bh_log2) * bpr) + (x >> bw_log2)) * block_bytes;
                for bit in 0..8u32 {
                    if (x & (1 << bit)) != 0 {
                        src |= p[8 + bit as usize];
                    }
                    if (y & (1 << bit)) != 0 {
                        src |= p[16 + bit as usize];
                    }
                }
                let s = src as usize;
                let d = (y * row_pitch + x * bpe) as usize;
                out[d..d + bpe as usize].copy_from_slice(&tiled[s..s + bpe as usize]);
            }
        }
    }

    #[test]
    fn detile_bc_kernel_matches_cpu_layout_detile_bit_for_bit() {
        for (element_bytes, swizzle) in [
            (8u32, Swizzle::SW_64KB_S),
            (16u32, Swizzle::SW_64KB_S),
            (16u32, Swizzle::SW_64KB_D),
        ] {
            let desc = Desc {
                dimension: Dimension::Tex2d,
                width: 512,
                height: 512,
                depth: 1,
                mips: 1,
                samples: 1,
                element_bytes,
                block: 4,
                swizzle,
            };
            let layout = Layout::new(&desc).expect("layout");
            assert!(supports(&layout, 0), "bpe={element_bytes} swizzle={swizzle:?}");
            let m = &layout.mips[0];
            let row_pitch = m.width * element_bytes;
            let params = parameters(&layout, 0, row_pitch).expect("params");
            let tiled: Vec<u8> = (0..layout.size as usize)
                .map(|i: usize| ((i.wrapping_mul(37) ^ (i >> 5)) & 0xff) as u8)
                .collect();
            let sub_bytes = (row_pitch * m.height) as usize;
            let mut cpu_out = vec![0u8; sub_bytes];
            layout
                .detile(&tiled, 0, 0, &mut cpu_out, row_pitch as usize, sub_bytes)
                .expect("cpu detile");
            let mut gpu_out = vec![0u8; sub_bytes];
            let base = layout.offset(0, 0, 0, 0).unwrap() as usize;
            sim_detile_bc(&tiled[base..], &mut gpu_out, &params);
            assert_eq!(gpu_out, cpu_out, "mismatch for bpe={element_bytes} swizzle={swizzle:?}");
        }
    }
}
