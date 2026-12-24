// (H131 R0 / R5) a fingerprint of this translator: its own source, its manifest and the exact versions it was built with
// (Cargo.lock: naga). The runtime puts it into the name of every SPIR-V file it keeps on disk (webgpu_vk.cpp
// spirv_cache_file), so a translator that changed never reads what another one wrote.
use std::fs;

fn main() {
    let mut h: u64 = 0xcbf29ce484222325;
    for f in ["src/lib.rs", "Cargo.toml", "Cargo.lock"] {
        println!("cargo:rerun-if-changed={f}");
        for b in fs::read(f).unwrap_or_default() {
            h = (h ^ b as u64).wrapping_mul(0x100000001b3);
        }
    }
    println!("cargo:rustc-env=PS2_SHADERC_FINGERPRINT={h:016x}");
}
