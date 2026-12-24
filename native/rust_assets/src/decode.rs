// The decoders, ported from native/texture_decode.cpp and native/solid_geometry.cpp (and prepare_texture's padding and
// opaque rule in gpu_renderer.cpp) to give the same bytes: H24's pictures must be identical to the C++ path's.

use crate::guest;
use std::collections::BTreeMap;
use std::sync::OnceLock;

// ---------------------------------------------------------------------------------------------------------------------
// textures

const PSMCT32: i32 = 0x00;
const PSMT8: i32 = 0x13;
const PSMT4: i32 = 0x14;

// GS page layouts, as runtime/src/gs/gs.cpp build_tables(): PSMCT32 64x32, PSMT8 128x64, PSMT4 128x128 (nibbles).
struct Tables {
    off32: Vec<u32>, // [32][64]
    off8: Vec<u32>,  // [64][128]
    off4: Vec<u32>,  // [128][128]
}

fn tables() -> &'static Tables {
    static T: OnceLock<Tables> = OnceLock::new();
    T.get_or_init(|| {
        const BLOCK32: [[i32; 8]; 4] = [[0, 1, 4, 5, 16, 17, 20, 21], [2, 3, 6, 7, 18, 19, 22, 23], [8, 9, 12, 13, 24, 25, 28, 29], [10, 11, 14, 15, 26, 27, 30, 31]];
        const COLUMN32: [[i32; 8]; 2] = [[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15]];
        const BLOCK16: [[i32; 4]; 8] = [[0, 2, 8, 10], [1, 3, 9, 11], [4, 6, 12, 14], [5, 7, 13, 15], [16, 18, 24, 26], [17, 19, 25, 27], [20, 22, 28, 30], [21, 23, 29, 31]];
        const COLUMN_WORD: [[[i32; 8]; 2]; 2] = [[[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15]], [[8, 9, 12, 13, 0, 1, 4, 5], [10, 11, 14, 15, 2, 3, 6, 7]]];
        let mut t = Tables { off32: vec![0; 32 * 64], off8: vec![0; 64 * 128], off4: vec![0; 128 * 128] };
        for y in 0..32i32 {
            for x in 0..64i32 {
                t.off32[(y * 64 + x) as usize] = (BLOCK32[(y / 8) as usize][(x / 8) as usize] * 256 + ((y & 7) / 2) * 64 + COLUMN32[(y & 1) as usize][(x & 7) as usize] * 4) as u32;
            }
        }
        for y in 0..64i32 {
            for x in 0..128i32 {
                let block = BLOCK32[((y / 16) & 3) as usize][((x / 16) & 7) as usize];
                let (wx, column, wy) = (x % 16, (y % 16) / 4, y % 4);
                let table = ((wy & 2) >> 1) ^ ((y / 4) & 1);
                let byte = ((wx & 8) >> 2) + ((wy & 2) >> 1);
                t.off8[(y * 128 + x) as usize] = (block * 256 + column * 64 + COLUMN_WORD[table as usize][(wy & 1) as usize][(wx & 7) as usize] * 4 + byte) as u32;
            }
        }
        for y in 0..128i32 {
            for x in 0..128i32 {
                let block = BLOCK16[((y / 16) & 7) as usize][((x / 32) & 3) as usize];
                let (wx, column, wy) = (x % 32, (y % 16) / 4, y % 4);
                let nibble = ((wx & 0x18) + ((wy & 2) << 1)) / 4;
                let table = ((wy & 2) >> 1) ^ (column & 1);
                t.off4[(y * 128 + x) as usize] = ((column * 64 + block * 256 + COLUMN_WORD[table as usize][(wy & 1) as usize][(wx & 7) as usize] * 4) * 2 + nibble) as u32;
            }
        }
        t
    })
}

fn page_address(bw: i32, x: i32, y: i32, pw: i32, ph: i32) -> u32 {
    let per_row = std::cmp::max(1, bw * 64 / pw);
    (((x / pw) + (y / ph) * per_row) * 8192) as u32
}

fn gs_rgba(word: u32) -> [u8; 4] {
    let a = (word >> 24) as u8 as i32;
    [word as u8, (word >> 8) as u8, (word >> 16) as u8, std::cmp::min(255, a * 2) as u8]
}

// Indices of a PSMT8 / PSMT4 image stored as uploaded through PSMCT32 (Is32BitSwizzelled).
fn unswizzle(src: u32, w: i32, h: i32, psm: i32, tbw: i32) -> Vec<u8> {
    let t = tables();
    let w32 = std::cmp::max(w / 2, 1);
    let h32 = std::cmp::max(if psm == PSMT8 { h / 2 } else { h / 4 }, 1);
    let bw32 = std::cmp::max(1, tbw / 2);
    let size = std::cmp::max(page_address(bw32, w32 - 1, h32 - 1, 64, 32) as usize + 8192, 8192);
    let mut mem = vec![0u8; size];
    for y in 0..h32 {
        for x in 0..w32 {
            let word = guest::rd_u32(src.wrapping_add(((y * w32 + x) * 4) as u32));
            let at = (page_address(bw32, x, y, 64, 32) + t.off32[((y & 31) * 64 + (x & 63)) as usize]) as usize;
            mem[at..at + 4].copy_from_slice(&word.to_le_bytes());
        }
    }
    let mut idx = vec![0u8; (w as usize) * (h as usize)];
    for y in 0..h {
        for x in 0..w {
            let v = if psm == PSMT8 {
                let at = (page_address(tbw, x, y, 128, 64) + t.off8[((y & 63) * 128 + (x & 127)) as usize]) as usize;
                if at < mem.len() { mem[at] } else { 0 }
            } else {
                let n = (page_address(tbw, x, y, 128, 128) * 2 + t.off4[((y & 127) * 128 + (x & 127)) as usize]) as usize;
                let b = if n / 2 < mem.len() { mem[n / 2] } else { 0 };
                if n & 1 != 0 { b >> 4 } else { b & 15 }
            };
            idx[(y as usize) * (w as usize) + x as usize] = v;
        }
    }
    idx
}

pub struct DecodedTexture {
    pub ok: bool,
    pub name_hash: u32,
    pub width: i32,
    pub height: i32,
    pub rgba: Vec<u8>,
}

// decode_texture (texture_decode.cpp): false (ok) when the format is not handled; then the image is empty.
fn decode_texture(info: u32) -> DecodedTexture {
    let mut out = DecodedTexture { ok: false, name_hash: 0, width: 0, height: 0, rgba: Vec::new() };
    let w = guest::rd_i16(info + 0x24) as i32;
    let h = guest::rd_i16(info + 0x26) as i32;
    let psm = (guest::rd_i8(info + 0x4A) as i32) & 0xFF;
    let image = guest::rd_u32(info + 0x90);
    let clut = guest::rd_u32(info + 0x94);
    if w <= 0 || h <= 0 || w > 2048 || h > 2048 || image == 0 {
        return out;
    }
    out.name_hash = guest::rd_u32(info + 0x20);
    out.width = w;
    out.height = h;
    let n = (w * h) as usize;
    out.rgba = vec![0u8; n * 4];
    if psm == PSMCT32 {
        for i in 0..n {
            let p = gs_rgba(guest::rd_u32(image.wrapping_add((i * 4) as u32)));
            out.rgba[i * 4..i * 4 + 4].copy_from_slice(&p);
        }
        out.ok = true;
        return out;
    }
    if psm != PSMT8 && psm != PSMT4 {
        return DecodedTexture { ok: false, name_hash: 0, width: 0, height: 0, rgba: Vec::new() };
    }
    // TextureImageInfo of the base level (ImageInfos at +0x52): TextureBufferWidth at +2, Is32BitSwizzelled at +3
    let tbw = std::cmp::max(2, guest::rd_u8(info + 0x52 + 2) as i32);
    let swizzled = guest::rd_u8(info + 0x52 + 3) != 0;
    let idx = if swizzled {
        unswizzle(image, w, h, psm, tbw)
    } else {
        let mut idx = vec![0u8; n];
        for (i, v) in idx.iter_mut().enumerate() {
            *v = if psm == PSMT8 {
                guest::rd_u8(image.wrapping_add(i as u32))
            } else {
                let b = guest::rd_u8(image.wrapping_add((i / 2) as u32));
                if i & 1 != 0 { b >> 4 } else { b & 15 }
            };
        }
        idx
    };
    let count: i32 = if psm == PSMT8 { 256 } else { 16 };
    let stored = std::cmp::max(0, guest::rd_i32(info + 0x3C) / 4);
    let mut pal = vec![[0u8; 4]; count as usize];
    for (i, p) in pal.iter_mut().enumerate() {
        let i = i as i32;
        // CSM1: entries 8-15 and 16-23 of every 32 are swapped in GS order
        let src = if count >= 32 { (i & !0x18) | ((i & 0x08) << 1) | ((i & 0x10) >> 1) } else { i };
        *p = if src < stored && clut != 0 { gs_rgba(guest::rd_u32(clut.wrapping_add((src * 4) as u32))) } else { [0, 0, 0, 0] };
    }
    for i in 0..n {
        out.rgba[i * 4..i * 4 + 4].copy_from_slice(&pal[idx[i] as usize]);
    }
    out.ok = true;
    out
}

// prepare_texture's decode (gpu_renderer.cpp): decode_texture, then padded to the GS size (2^ShiftWidth x 2^ShiftHeight,
// edge texels repeated), then made opaque when the texture's ALPHA register (alpha: AlphaBits) outputs the texel colour
// whatever its alpha.
pub fn prepare_texture(info: u32, alpha: u8) -> DecodedTexture {
    let mut t = decode_texture(info);
    let gw = 1i32 << (guest::rd_i8(info + 0x48) as i32).clamp(0, 10);
    let gh = 1i32 << (guest::rd_i8(info + 0x49) as i32).clamp(0, 10);
    if t.ok && (gw > t.width || gh > t.height) && t.width > 0 && t.height > 0 {
        let mut padded = vec![0u8; (gw as usize) * (gh as usize) * 4];
        for y in 0..gh {
            for x in 0..gw {
                let from = ((std::cmp::min(y, t.height - 1) as usize) * (t.width as usize) + std::cmp::min(x, t.width - 1) as usize) * 4;
                let to = ((y as usize) * (gw as usize) + x as usize) * 4;
                padded[to..to + 4].copy_from_slice(&t.rgba[from..from + 4]);
            }
        }
        t.rgba = padded;
        t.width = gw;
        t.height = gh;
    }
    if t.ok && (alpha & 3) == ((alpha >> 2) & 3) && ((alpha >> 6) & 3) == 0 {
        for a in t.rgba.iter_mut().skip(3).step_by(4) {
            *a = 0xFF;
        }
    }
    t
}

// ---------------------------------------------------------------------------------------------------------------------
// meshes (solid_geometry.cpp)

// the C++ Vertex (solid_geometry.hpp), byte for byte
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Vertex {
    pub x: f32,
    pub y: f32,
    pub z: f32,
    pub s: f32,
    pub t: f32,
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
    pub nx: i8,
    pub ny: i8,
    pub nz: i8,
    pub pad: i8,
    pub q: f32,
    pub bones: u32,
}

impl Default for Vertex {
    fn default() -> Self {
        Vertex { x: 0.0, y: 0.0, z: 0.0, s: 0.0, t: 0.0, r: 0, g: 0, b: 0, a: 0, nx: 0, ny: 0, nz: 0, pad: 0, q: 1.0, bones: 0 }
    }
}

pub struct Strip {
    pub texture_info: u32,
    pub texture_hash: u32,
    pub entry: i32,
    pub vertices: Vec<Vertex>,
    pub indices: Vec<u16>,
}

pub struct Mesh {
    pub solid: u32,
    pub name_hash: u32,
    pub strips: Vec<Strip>,
    pub triangles: u64,
    pub max_bone: i32,
}

#[derive(Clone, Copy)]
struct Unpack {
    data: u32,
    bytes: u32,
}

// VIF UNPACKs of one strip by VU1 address
fn unpacks(mut pos: u32, end: u32) -> BTreeMap<i32, Unpack> {
    let mut out = BTreeMap::new();
    while pos < end {
        let w = guest::rd_u32(pos);
        pos = pos.wrapping_add(4);
        let (cmd, num, imm) = (w >> 24, (w >> 16) & 0xFF, w & 0xFFFF);
        let c = cmd & 0x7F;
        if c >= 0x60 {
            let vn = ((c >> 2) & 3) as i32;
            let vl = (c & 3) as i32;
            let n = if num != 0 { num as i32 } else { 256 };
            let size = if vl < 3 { (((vn + 1) * (32 >> vl) * n + 31) / 32 * 4) as u32 } else { ((2 * n + 3) & !3) as u32 };
            out.insert((imm & 0x3FF) as i32, Unpack { data: pos, bytes: size });
            pos = pos.wrapping_add(size);
        } else if c == 0x50 || c == 0x51 {
            pos = pos.wrapping_add(imm.wrapping_mul(16));
        } else if c == 0x20 {
            pos = pos.wrapping_add(4);
        } else if c == 0x30 || c == 0x31 {
            pos = pos.wrapping_add(16);
        }
    }
    out
}

// GS ADC per vertex from the VU random register trick (see solid_geometry.cpp adc_flags)
fn adc_flags(seed: &[u32; 4], nv: i32) -> Vec<bool> {
    const MASK: u32 = (1 << 23) - 1;
    let rnext = |r: u32| ((r << 1) | (((r >> 4) ^ (r >> 22)) & 1)) & MASK;
    let groups = (nv + 3) / 4;
    let mut r = seed[0] & MASK;
    let mut out = Vec::new();
    for call in 0..groups {
        let slot = 13 - groups + call;
        if slot == 1 {
            r = seed[0] & MASK;
        } else if slot == 5 {
            r = seed[2] & MASK;
        } else if slot == 9 {
            r = seed[3] & MASK;
        }
        for _ in 0..(if call == 0 { 7 } else { 4 }) {
            r = rnext(r);
            out.push((r >> 15) & 1 != 0);
        }
    }
    out.resize(nv as usize, false);
    out
}

// x4 y4 z4 per full group of 4, then x[r] y[r] z[r] for the tail
fn soa3<T: Copy>(v: &[T], nv: i32, k: i32) -> [T; 3] {
    let (full, rem) = (nv / 4, nv % 4);
    if k < full * 4 {
        let (b, j) = ((k / 4) * 12, k % 4);
        [v[(b + j) as usize], v[(b + 4 + j) as usize], v[(b + 8 + j) as usize]]
    } else {
        let (b, j) = (full * 12, k - full * 4);
        [v[(b + j) as usize], v[(b + rem + j) as usize], v[(b + 2 * rem + j) as usize]]
    }
}

pub fn decode_solid(solid: u32) -> Mesh {
    let mut mesh = Mesh { solid, name_hash: guest::rd_u32(solid + 0x8), strips: Vec::new(), triangles: 0, max_bone: -1 };
    let table = guest::rd_u32(solid + 0xB0);
    let textures = guest::rd_u32(solid + 0xB8);
    let nstrips = guest::rd_i16(solid + 0x34) as i32;
    let ntex = guest::rd_i16(solid + 0xAC) as i32;
    if table == 0 || nstrips <= 0 || nstrips > 4096 {
        return mesh;
    }
    for i in 0..nstrips {
        let e = table.wrapping_add((i as u32) * 0x40);
        let data = guest::rd_u32(e + 0x8);
        let qwords = guest::rd_u16(e + 0xC) as u32;
        if data == 0 || qwords == 0 {
            continue;
        }
        let blocks = unpacks(data, data.wrapping_add(qwords * 16));
        let (Some(b0), Some(b1)) = (blocks.get(&0).copied(), blocks.get(&1).copied()) else { continue };
        let nv = guest::rd_u8(b0.data) as i32;
        if nv < 3 {
            continue;
        }
        // positions: all UNPACKs between VU addresses 2 and 31, in address order (kept as bits, as the C++ copies them)
        let mut xyz: Vec<u32> = Vec::new();
        for (&addr, u) in &blocks {
            if (2..32).contains(&addr) {
                let mut o = 0u32;
                while o + 4 <= u.bytes {
                    xyz.push(guest::rd_u32(u.data.wrapping_add(o)));
                    o += 4;
                }
            }
        }
        if (xyz.len() as i32) < nv * 3 {
            continue;
        }
        let mut st: Vec<f32> = Vec::new();
        if let Some(u) = blocks.get(&32) {
            let mut o = 0u32;
            while o + 4 <= u.bytes {
                st.push(f32::from_bits(guest::rd_u32(u.data.wrapping_add(o))));
                o += 4;
            }
        }
        // an odd strip's last vertex: its (s, t) in its own V2 UNPACK at the VU address after the pairs (32 + nv / 2), as the
        // C++ decoder (2026-11-26: read as (0, 0) before - the corner texel on every odd strip's last vertex)
        let tail_st = if nv % 2 == 1 {
            match blocks.get(&(32 + nv / 2)) {
                Some(u) if u.bytes >= 8 => Some((f32::from_bits(guest::rd_u32(u.data)), f32::from_bits(guest::rd_u32(u.data.wrapping_add(4))))),
                _ => None,
            }
        } else {
            None
        };
        let mut nrm: Vec<i8> = Vec::new();
        if let Some(u) = blocks.get(&92) {
            for o in 0..u.bytes {
                nrm.push(guest::rd_i8(u.data.wrapping_add(o)));
            }
        }
        let seed = [guest::rd_u32(b1.data), guest::rd_u32(b1.data.wrapping_add(4)), guest::rd_u32(b1.data.wrapping_add(8)), guest::rd_u32(b1.data.wrapping_add(12))];
        let mut sm = Strip { texture_info: 0, texture_hash: 0, entry: i, vertices: vec![Vertex::default(); nv as usize], indices: Vec::new() };
        let tex = guest::rd_i8(e) as i32;
        if tex >= 0 && tex < ntex && textures != 0 {
            let entry = textures.wrapping_add((tex as u32) * 0x8);
            sm.texture_hash = guest::rd_u32(entry);
            sm.texture_info = guest::rd_u32(entry + 0x4);
        }
        let colours = blocks.get(&52).copied().filter(|u| u.bytes >= (2 * nv) as u32);
        for k in 0..nv {
            let v = &mut sm.vertices[k as usize];
            let p = soa3(&xyz, nv, k);
            v.x = f32::from_bits(p[0]);
            v.y = f32::from_bits(p[1]);
            v.z = f32::from_bits(p[2]);
            // DoBlendingOnStrip: bone A = bits(x) & 0xFF, bone B = bits(y) & 0xFF, weight = bits(z) & 0xFF
            let (a, b, w) = (p[0] & 0xFF, p[1] & 0xFF, p[2] & 0xFF);
            v.bones = a | b << 8 | w << 16;
            if w != 1 {
                mesh.max_bone = std::cmp::max(mesh.max_bone, a as i32);
            }
            if w != 0 {
                mesh.max_bone = std::cmp::max(mesh.max_bone, b as i32);
            }
            // eStripDataE::GetElementST0: per vertex pair (s0, t0, t1, s1); an odd tail vertex in its own block (above)
            let q = ((k >> 1) * 4) as usize;
            if k < (nv >> 1) << 1 {
                if q + 3 < st.len() {
                    v.s = if k & 1 != 0 { st[q + 3] } else { st[q] };
                    v.t = if k & 1 != 0 { st[q + 2] } else { st[q + 1] };
                }
            } else if let Some((s, t)) = tail_st {
                v.s = s;
                v.t = t;
            } else if q + 2 < st.len() {
                v.s = st[q + 1];
                v.t = st[q + 2];
            }
            let c: u16 = match colours {
                Some(u) => guest::rd_u16(u.data.wrapping_add((2 * k) as u32)),
                None => 0xFFFF,
            };
            v.r = ((c & 31) * 8) as u8;
            v.g = (((c >> 5) & 31) * 8) as u8;
            v.b = (((c >> 10) & 31) * 8) as u8;
            v.a = if c & 0x8000 != 0 { 0x80 } else { 0 };
            // normals: x4 y4 z4 per group of 4, the last group padded to 4 as well
            if nrm.len() as i32 >= (nv + 3) / 4 * 12 {
                let base = ((k / 4) * 12 + k % 4) as usize;
                v.nx = nrm[base];
                v.ny = nrm[base + 4];
                v.nz = nrm[base + 8];
            }
        }
        let adc = adc_flags(&seed, nv);
        let mut start = 0i32;
        for k in 0..nv {
            let ku = k as usize;
            if adc[ku] && (k == 0 || !adc[ku - 1]) {
                start = k;
            }
            if k >= 2 && !adc[ku] {
                let even = (k - start) % 2 == 0;
                sm.indices.push((if even { k - 2 } else { k - 1 }) as u16);
                sm.indices.push((if even { k - 1 } else { k - 2 }) as u16);
                sm.indices.push(k as u16);
            }
        }
        mesh.triangles += (sm.indices.len() / 3) as u64;
        mesh.strips.push(sm);
    }
    mesh
}
