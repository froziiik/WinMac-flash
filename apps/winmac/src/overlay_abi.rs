//! mac: the C functions a plugin finds on `winmac.exe` with `GetProcAddress` to draw its menu on native Metal
//! (`winmac_gpu::external_overlay`; exported by `build.rs`, described in `docs/macos.md`).

use std::ffi::c_void;

use winmac_gpu::external_overlay::{self as overlay, Cmd, Tick, Vert};

/// Sets (or, with null, ends) the call made before each present. 1 when overlays are drawn, 0 when they are not
/// (another graphics backend, or `WINMAC_METAL_EXT_OVERLAY=0`).
#[unsafe(no_mangle)]
pub extern "C" fn winmac_overlay_register(tick: Option<Tick>, user: *mut c_void) -> i32 {
    i32::from(overlay::register(tick, user))
}

/// A straight-alpha RGBA8 texture's number; 0 when it could not be made.
///
/// # Safety
/// `pixels` names `width * height * 4` readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn winmac_overlay_create_texture(
    width: u32,
    height: u32,
    pixels: *const u8,
) -> u64 {
    // SAFETY: the caller's promise.
    unsafe { overlay::create_texture(width, height, pixels) }
}

#[unsafe(no_mangle)]
pub extern "C" fn winmac_overlay_destroy_texture(texture: u64) {
    overlay::destroy_texture(texture);
}

/// The triangles shown from the next present on.
///
/// # Safety
/// Each pointer names as many readable elements as the count after it.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn winmac_overlay_submit(
    view_width: f32,
    view_height: f32,
    verts: *const Vert,
    vert_count: u32,
    indices: *const u16,
    index_count: u32,
    cmds: *const Cmd,
    cmd_count: u32,
) {
    // SAFETY: the caller's promise.
    unsafe {
        overlay::submit(
            (view_width, view_height),
            (verts, vert_count),
            (indices, index_count),
            (cmds, cmd_count),
        );
    }
}

/// 1 while the plugin's menu wants the pointer (mouse look lets it go and takes no click), 0 when it is closed.
#[unsafe(no_mangle)]
pub extern "C" fn winmac_overlay_pointer(wanted: i32) {
    overlay::pointer(wanted != 0);
}
