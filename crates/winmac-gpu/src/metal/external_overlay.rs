//! Generic external ImGui overlay host for `WINMAC_GPU=metal`.
//!
//! Mod loaders such as VISE discover the exported `winmac_overlay_*` C symbols
//! via `GetProcAddress(GetModuleHandleW(NULL), ...)` and render Dear ImGui draw
//! lists directly on WinMac's existing Metal device (entry 30 in
//! `tools/macos/metal-bridge.sh`) without initializing D3D12/D3DMetal.

use std::ffi::c_void;
use std::sync::Mutex;

use super::bridge::{Call, ExtOverlayArgs};

/// Per-frame callback registered by an external overlay host (e.g. `vise_core.dll`).
/// Called on the presenting thread right before Metal `Present` with the game's
/// real Win32 `HWND` and logical viewport size.
pub type TickFn = unsafe extern "C" fn(user: *mut c_void, hwnd: *mut c_void, width: u32, height: u32);

/// Dear ImGui-compatible vertex (`ImDrawVert`, 20 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct OverlayVert {
    pub x: f32,
    pub y: f32,
    pub u: f32,
    pub v: f32,
    pub rgba: u32,
}

/// Dear ImGui-compatible draw command (32 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct OverlayCmd {
    pub clip_x: f32,
    pub clip_y: f32,
    pub clip_z: f32,
    pub clip_w: f32,
    pub texture_id: u64,
    pub elem_count: u32,
    pub idx_offset: u32,
    pub vtx_offset: i32,
    pub _pad: u32,
}

struct Registered {
    tick: TickFn,
    user: usize,
}

static CALLBACK: Mutex<Option<Registered>> = Mutex::new(None);

/// Registers (or clears when `tick` is `None`) the per-frame overlay callback.
/// Returns `1` on success (`WINMAC_GPU=metal` active), `0` otherwise.
pub fn register(tick: Option<TickFn>, user: *mut c_void) -> i32 {
    if !super::on() {
        return 0;
    }
    let mut slot = CALLBACK.lock().unwrap_or_else(|e| e.into_inner());
    *slot = tick.map(|f| Registered { tick: f, user: user as usize });
    if slot.is_some() {
        tracing::info!("metal: external ImGui overlay host registered");
    } else {
        submit(0.0, 0.0, std::ptr::null(), 0, std::ptr::null(), 0, std::ptr::null(), 0);
        tracing::info!("metal: external ImGui overlay host unregistered");
    }
    1
}

/// Uploads an 8-bit straight-alpha RGBA texture to Metal. Returns a non-zero
/// handle on success, or `0` on failure.
pub fn create_texture(width: u32, height: u32, rgba_pixels: *const u8) -> u64 {
    if width == 0 || height == 0 || rgba_pixels.is_null() {
        return 0;
    }
    let Some(m) = super::metal() else {
        return 0;
    };
    let mut args = ExtOverlayArgs {
        op: 0,
        width: u64::from(width),
        height: u64::from(height),
        pixels: rgba_pixels as u64,
        ..Default::default()
    };
    // SAFETY: `rgba_pixels` is valid for `width * height * 4` bytes until `Call::ExtOverlay` returns.
    unsafe { m.bridge.call(Call::ExtOverlay, &mut args) };
    if args.ok != 0 { args.handle } else { 0 }
}

/// Releases a texture handle previously returned by [`create_texture`].
pub fn destroy_texture(texture_id: u64) {
    if texture_id == 0 {
        return;
    }
    let Some(m) = super::metal() else {
        return;
    };
    let mut args = ExtOverlayArgs { op: 1, handle: texture_id, ..Default::default() };
    // SAFETY: valid `ExtOverlayArgs`.
    unsafe { m.bridge.call(Call::ExtOverlay, &mut args) };
}

/// Submits a frame's ImGui draw list to the Metal bridge (pass `cmd_count == 0`
/// to clear the overlay).
#[allow(clippy::too_many_arguments)]
pub fn submit(
    vp_width: f32,
    vp_height: f32,
    verts: *const OverlayVert,
    vtx_count: u32,
    indices: *const u16,
    idx_count: u32,
    cmds: *const OverlayCmd,
    cmd_count: u32,
) {
    let Some(m) = super::metal() else {
        return;
    };
    let vp_bits = u64::from(vp_width.to_bits()) | (u64::from(vp_height.to_bits()) << 32);
    let mut args = ExtOverlayArgs {
        op: 2,
        verts: verts as u64,
        vtx_count: u64::from(vtx_count),
        indices: indices as u64,
        idx_count: u64::from(idx_count),
        cmds: cmds as u64,
        cmd_count: u64::from(cmd_count),
        vp_bits,
        ..Default::default()
    };
    // SAFETY: caller buffers live until `Call::ExtOverlay` finishes copying them.
    unsafe { m.bridge.call(Call::ExtOverlay, &mut args) };
}

/// Invoked once per Metal present (before `Call::Present`) so the registered
/// external overlay renders its ImGui draw list for this frame.
pub(crate) fn tick(hwnd: usize, width: u32, height: u32) {
    let cb = {
        let slot = CALLBACK.lock().unwrap_or_else(|e| e.into_inner());
        slot.as_ref().map(|r| (r.tick, r.user))
    };
    if let Some((f, user)) = cb {
        // SAFETY: `f` and `user` were registered by the in-process overlay host; `hwnd` is WinMac's window.
        unsafe { f(user as *mut c_void, hwnd as *mut c_void, width, height) };
    }
}
