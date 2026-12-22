//! Builds libdeflate's decompression (Eric Biggers, MIT; COPYING beside its sources) from
//! `WINMAC_DEFLATE_SRC` or by default `third-party/libdeflate-1.27` in this workspace: the DEFLATE
//! and zlib decompressors, Adler-32, utilities, and runtime CPU feature detection (x86 and ARM).

use std::path::PathBuf;

fn main() {
    let root = std::env::var_os("WINMAC_DEFLATE_SRC")
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
                .join("..")
                .join("..")
                .join("third-party")
                .join("libdeflate-1.27")
        });
    println!("cargo:rerun-if-env-changed=WINMAC_DEFLATE_SRC");
    println!("cargo:rerun-if-changed={}", root.display());
    if !root.join("libdeflate.h").exists() {
        panic!(
            "libdeflate: no sources at {} (set WINMAC_DEFLATE_SRC)",
            root.display()
        );
    }
    let lib = root.join("lib");
    let target_arch = std::env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let mut files = vec![
        lib.join("utils.c"),
        lib.join("deflate_decompress.c"),
        lib.join("zlib_decompress.c"),
        lib.join("adler32.c"),
    ];
    // Only the target's own: ARM64EC's clang also defines `__x86_64__`, but cannot build the x86 file.
    match target_arch.as_str() {
        "x86" | "x86_64" => files.push(lib.join("x86").join("cpu_features.c")),
        "arm" | "aarch64" | "arm64ec" => files.push(lib.join("arm").join("cpu_features.c")),
        _ => {}
    }
    cc::Build::new()
        .include(&root)
        .std("c11")
        .files(files)
        .warnings(false)
        .opt_level(2)
        .compile("winmac_deflate");
}
