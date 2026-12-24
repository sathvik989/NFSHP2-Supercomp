// H26 #2 stage B in Rust (the lead's call): a model draw's data packed where its job is built (compose.cpp build_job, the
// builder thread) instead of on the render thread at its marker. Given pointers to the GpuDraw's own arrays, it writes
// what gpu_renderer.cpp compose_draw would write that does not depend on the GS context at the marker: the draw-only
// part of DrawU, the part list (the decoded mesh's strips, filtered as compose_draw filters them) and the parts' 112-byte
// Part records. compose_draw then copies the block and patches the context's fields and the batch's bone index. The same
// bytes as before (NFS_PACK_CHECK compares them).

// GpuDraw::Shade, byte for byte
#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsShade {
    pub material: [u32; 16],
    pub flags: u32,
    pub clip_screen: [f32; 8],
}

#[repr(C)]
pub struct NfsPackIn {
    pub local_clip: *const f32, // 16
    pub light: *const f32,      // 72
    pub env_size: [f32; 2],
    pub env_map: [f32; 3],
    pub vram_texture: [f32; 5],
    // the decoded mesh's strips in order: vertex and index counts and their eStripEntry
    pub strip_vertices: *const u32,
    pub strip_indices: *const u32,
    pub strip_entries: *const i32,
    pub strip_count: u32,
    // per eStripEntry: whether the draw draws it (a texture in GpuDraw::strip_textures), and its shade
    pub textured: *const u8,
    pub entry_count: u32,
    pub shade: *const NfsShade,
    pub shade_count: u32,
}

#[repr(C)]
pub struct NfsPackOut {
    pub u: *mut f32,             // 112: DrawU, zeros where the marker fills in
    pub parts: *mut [u32; 4],    // strip_count at most: first index, index count, base vertex, entry (as u32)
    pub records: *mut u8,        // strip_count * 112 (kPartSize)
    pub part_count: *mut u32,
}

const PART_SIZE: usize = 112;  // gpu_renderer.cpp kPartSize

/// Packs one model draw (see above). The caller sizes the outputs for strip_count parts.
#[no_mangle]
pub extern "C" fn nfs_pack_draw(input: *const NfsPackIn, out: *const NfsPackOut) {
    if input.is_null() || out.is_null() {
        return;
    }
    // SAFETY: the caller passes its draw's arrays with the counts given, and outputs sized as documented
    let (i, o) = unsafe { (&*input, &*out) };
    let u = unsafe { std::slice::from_raw_parts_mut(o.u, 112) };
    u.fill(0.0);
    let local_clip = unsafe { std::slice::from_raw_parts(i.local_clip, 16) };
    u[..16].copy_from_slice(local_clip);
    u[20] = i.env_size[0];
    u[21] = i.env_size[1];
    let light = unsafe { std::slice::from_raw_parts(i.light, 72) };
    u[24..96].copy_from_slice(light);
    u[96] = i.env_map[0];
    u[97] = i.env_map[1];
    u[98] = i.env_map[2];
    let vram = i.vram_texture[3] > 0.0;
    if vram {  // a GS-memory texture in the env map slots
        u[96] = i.vram_texture[0];
        u[97] = i.vram_texture[1];
        u[98] = i.vram_texture[2];
        u[20] = i.vram_texture[3];
        u[21] = i.vram_texture[4];
    }
    let n = i.strip_count as usize;
    let (vertices, indices, entries) = unsafe {
        (std::slice::from_raw_parts(i.strip_vertices, n), std::slice::from_raw_parts(i.strip_indices, n), std::slice::from_raw_parts(i.strip_entries, n))
    };
    let textured = unsafe { std::slice::from_raw_parts(i.textured, i.entry_count as usize) };
    let shade = unsafe { std::slice::from_raw_parts(i.shade, i.shade_count as usize) };
    let parts = unsafe { std::slice::from_raw_parts_mut(o.parts, n) };
    let records = unsafe { std::slice::from_raw_parts_mut(o.records, n * PART_SIZE) };
    let default_shade = NfsShade { material: [0; 16], flags: 0, clip_screen: [1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0] };
    let (mut first_index, mut base_vertex, mut count) = (0u32, 0u32, 0usize);
    for k in 0..n {
        let (nv, ni, entry) = (vertices[k], indices[k], entries[k]);
        // the renderer's Mesh::Part of this strip (build_mesh: indices and vertices one after the other)
        let (fi, bv) = (first_index, base_vertex);
        first_index += ni;
        base_vertex += nv;
        if ni == 0 || entry < 0 || entry as u32 >= i.entry_count || textured[entry as usize] == 0 {
            continue;
        }
        parts[count] = [fi, ni, bv, entry as u32];
        let sh = if (entry as usize) < shade.len() { shade[entry as usize] } else { default_shade };
        let rec = &mut records[count * PART_SIZE..(count + 1) * PART_SIZE];
        rec.fill(0);
        for (w, v) in sh.material.iter().enumerate() {
            rec[w * 4..w * 4 + 4].copy_from_slice(&v.to_le_bytes());
        }
        let flags = sh.flags | if vram { 0x20000 } else { 0 };
        rec[64..68].copy_from_slice(&flags.to_le_bytes());
        // 72..76: the bone palette's place in the batch (compose_draw at the queue)
        for (w, v) in sh.clip_screen.iter().enumerate() {
            rec[80 + w * 4..84 + w * 4].copy_from_slice(&v.to_bits().to_le_bytes());
        }
        count += 1;
    }
    unsafe { *o.part_count = count as u32 };
}
