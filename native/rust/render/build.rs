// the C ABI's Rust side, generated from the one definition (native/render_abi.h). (2026-12-23, the installer: llvm-mingw on
// Windows has no libclang.dll for bindgen) render_abi_made.rs - the same bindings made ahead, stamped with the header's
// FNV-1a 64 - is used while the header is unchanged; bindgen runs otherwise
fn fnv1a64(bytes: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in bytes.iter().filter(|&&b| b != b'\r') {
        h = (h ^ b as u64).wrapping_mul(0x100000001b3);
    }
    h
}

fn main() {
    let header = "../../render_abi.h";
    let made = "render_abi_made.rs";
    println!("cargo:rerun-if-changed={header}");
    println!("cargo:rerun-if-changed={made}");
    let out = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap()).join("render_abi.rs");
    if let (Ok(h), Ok(m)) = (std::fs::read(header), std::fs::read_to_string(made)) {
        let stamp = format!("// render_abi.h fnv1a64 {:016x} ", fnv1a64(&h));
        if m.starts_with(&stamp) {
            std::fs::write(&out, m).expect("render_abi.rs");
            return;
        }
    }
    bindgen::Builder::default()
        .header(header)
        .allowlist_type("NfsR.*")
        .allowlist_var("NFS_RENDER_ABI")
        .derive_copy(true)
        .layout_tests(false)
        .generate()
        .expect("bindgen: native/render_abi.h")
        .write_to_file(out)
        .expect("render_abi.rs");
}
