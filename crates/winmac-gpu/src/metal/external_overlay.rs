//! mac: a plugin's overlay on native Metal (`WINMAC_GPU=metal`).
//!
//! With this backend there is no D3D12 swap chain for a plugin's menu to draw on. `winmac.exe` exports four C
//! functions instead (`winmac_overlay_*`, `apps/winmac/src/overlay_abi.rs`): a plugin registers a call made on the
//! presenting thread just before each present, makes its textures and hands over triangles laid out as Dear ImGui's.
//! The bridge draws them last over every picture shown, the made frames too (entry 31,
//! `tools/metal/bridge/ext-overlay.h`). Nothing runs until a plugin registers; `WINMAC_METAL_EXT_OVERLAY=0`
//! refuses it.

use std::ffi::c_void;
#[cfg(windows)]
use std::sync::Mutex;

#[cfg(windows)]
use super::bridge::{Call, ExtOverlayArgs};

/// A plugin's call before each present: its own pointer, the window (`HWND`) and the picture's width and height,
/// the coordinates a list that covers the picture uses.
pub type Tick = unsafe extern "C" fn(user: *mut c_void, hwnd: *mut c_void, width: u32, height: u32);

/// A vertex, as `ImDrawVert`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct Vert {
    pub pos: [f32; 2],
    pub uv: [f32; 2],
    /// Straight alpha, red in the lowest byte.
    pub rgba: u32,
}

/// Triangles of one texture inside one clip rectangle.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct Cmd {
    /// Left, top, right, bottom, in the list's coordinates.
    pub clip: [f32; 4],
    /// A number [`create_texture`] returned; others draw nothing.
    pub texture: u64,
    pub index_count: u32,
    pub first_index: u32,
    pub base_vertex: i32,
    pub reserved: u32,
}

#[cfg(windows)]
static TICK: Mutex<Option<(Tick, usize)>> = Mutex::new(None);

#[cfg(windows)]
fn call(mut args: ExtOverlayArgs) -> Option<u64> {
    let metal = super::metal()?;
    // SAFETY: the entry's struct; the bridge copies what its pointers name before it returns.
    unsafe { metal.bridge.call(Call::ExtOverlay, &mut args) };
    (args.ok != 0).then_some(args.handle)
}

/// Sets the call made before each present; `None` ends it and clears the overlay. Whether this backend draws
/// overlays. A call already under way on the presenting thread may still finish after this returns.
#[cfg(windows)]
pub fn register(tick: Option<Tick>, user: *mut c_void) -> bool {
    if !super::on() || std::env::var("WINMAC_METAL_EXT_OVERLAY").is_ok_and(|v| v.trim() == "0") {
        return false;
    }
    *TICK.lock().unwrap_or_else(|e| e.into_inner()) = tick.map(|f| (f, user as usize));
    if tick.is_none() {
        call(ExtOverlayArgs {
            op: 2,
            ..Default::default()
        });
    }
    tracing::info!(on = tick.is_some(), "metal: a plugin's overlay");
    true
}

/// A texture of `width` x `height` RGBA8 texels with straight alpha; 0 when it could not be made.
///
/// # Safety
/// `pixels` is null or names `width * height * 4` readable bytes.
#[cfg(windows)]
pub unsafe fn create_texture(width: u32, height: u32, pixels: *const u8) -> u64 {
    let args = ExtOverlayArgs {
        op: 0,
        width: u64::from(width),
        height: u64::from(height),
        pixels: pixels as u64,
        ..Default::default()
    };
    call(args).unwrap_or(0)
}

/// Gives up a texture of [`create_texture`]'s; a present on its way keeps it until it is done.
#[cfg(windows)]
pub fn destroy_texture(texture: u64) {
    if texture != 0 {
        call(ExtOverlayArgs {
            op: 1,
            handle: texture,
            ..Default::default()
        });
    }
}

/// The triangles drawn from the next present on, until the next list; none when `cmds.1` is 0. Commands whose
/// indices or vertices lie outside the list are left out.
///
/// # Safety
/// Each pointer is null or names as many readable elements as the count beside it.
#[cfg(windows)]
pub unsafe fn submit(
    view: (f32, f32),
    verts: (*const Vert, u32),
    indices: (*const u16, u32),
    cmds: (*const Cmd, u32),
) {
    call(ExtOverlayArgs {
        op: 2,
        verts: verts.0 as u64,
        vert_count: u64::from(verts.1),
        indices: indices.0 as u64,
        index_count: u64::from(indices.1),
        cmds: cmds.0 as u64,
        cmd_count: u64::from(cmds.1),
        view_w: view.0,
        view_h: view.1,
        ..Default::default()
    });
}

/// Whether a plugin's menu wants the pointer: mouse look lets it go until it does not.
#[cfg(windows)]
pub fn pointer(wanted: bool) {
    call(ExtOverlayArgs {
        op: 3,
        handle: u64::from(wanted),
        ..Default::default()
    });
}

/// Makes the plugin's call, on the presenting thread ahead of the present that shows what it submits.
#[cfg(windows)]
pub(crate) fn tick(hwnd: usize, (width, height): (u32, u32)) {
    // Taken out of the lock first: the plugin may register again from inside its call.
    let tick = *TICK.lock().unwrap_or_else(|e| e.into_inner());
    if let Some((f, user)) = tick {
        // SAFETY: the plugin registered this function with this pointer.
        unsafe { f(user as *mut c_void, hwnd as *mut c_void, width, height) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{offset_of, size_of};

    /// Plugins are built against these layouts, and so is the bridge.
    #[test]
    fn layouts_are_the_exported_ones() {
        assert_eq!(
            (
                size_of::<Vert>(),
                offset_of!(Vert, uv),
                offset_of!(Vert, rgba)
            ),
            (20, 8, 16)
        );
        assert_eq!(
            (
                size_of::<Cmd>(),
                offset_of!(Cmd, texture),
                offset_of!(Cmd, index_count)
            ),
            (40, 16, 24)
        );
        assert_eq!(
            (offset_of!(Cmd, first_index), offset_of!(Cmd, base_vertex)),
            (28, 32)
        );
        assert_eq!(size_of::<super::super::bridge::ExtOverlayArgs>(), 104);
    }

    /// A plugin's whole round through the real bridge, short of a present.
    #[cfg(windows)]
    #[test]
    #[ignore = "needs WINMAC_GPU=metal, WINMAC_METAL_DLL and the built bridge on WINEDLLPATH"]
    fn a_plugin_draws_through_the_bridge() {
        unsafe extern "C" fn draw(user: *mut c_void, hwnd: *mut c_void, width: u32, height: u32) {
            assert_eq!((hwnd as usize, width, height), (7, 1920, 1080));
            let texel = [255u8; 4];
            // SAFETY: one texel.
            let texture = unsafe { create_texture(1, 1, texel.as_ptr()) };
            let vert = |x, y| Vert {
                pos: [x, y],
                uv: [0.5; 2],
                rgba: u32::MAX,
            };
            let verts = [vert(0.0, 0.0), vert(1920.0, 0.0), vert(0.0, 1080.0)];
            let cmd = Cmd {
                clip: [0.0, 0.0, 1920.0, 1080.0],
                texture,
                index_count: 3,
                first_index: 0,
                base_vertex: 0,
                reserved: 0,
            };
            // SAFETY: the arrays and their lengths.
            unsafe {
                submit(
                    (1920.0, 1080.0),
                    (verts.as_ptr(), 3),
                    ([0u16, 1, 2].as_ptr(), 3),
                    (&cmd, 1),
                )
            };
            // SAFETY: the test's own counter.
            unsafe { *user.cast::<u64>() = texture };
        }
        let mut texture = 0u64;
        assert!(register(Some(draw), (&raw mut texture).cast()));
        tick(7, (1920, 1080));
        assert_ne!(texture, 0);
        destroy_texture(texture);
        assert!(register(None, std::ptr::null_mut()));
        texture = 0;
        tick(7, (1920, 1080));
        assert_eq!(texture, 0, "no call once the plugin ended it");
    }
}
