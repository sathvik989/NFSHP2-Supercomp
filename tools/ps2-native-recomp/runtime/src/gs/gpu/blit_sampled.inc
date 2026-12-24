R"WGSL(
// one bilinear sample at p (source pixels, a texel's centre at + 0.5), never past the picture's own edge (the texture can be larger)
fn tap_of(base: u32, p: vec2<f32>) -> vec4<f32> {
    let q = clamp(p, vec2<f32>(0.5), vec2<f32>(f32(blit.width), f32(blit.height)) - 0.5) / vec2<f32>(textureDimensions(picture_now));
    if (base == blit.current) { return textureSampleLevel(picture_now, smooth_tap, q, 0.0); }
    return textureSampleLevel(picture_before, smooth_tap, q, 0.0);
}

fn tap(p: vec2<f32>) -> vec3<f32> {
    var c = tap_of(blit.current, p).rgb;
    if (blit.blend != 0u) { c = (c + tap_of(blit.previous, p).rgb) * 0.5; }
    return c;
}

// sharp_scene's picture: the cubic's 4 x 4 as 9 samples (its two middle columns and rows have one sign: one sample between them), the four
// neighbours one sample each
fn sharp_scene_sampled(uv: vec2<f32>) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let at = uv * size;
    let o = floor(at - 0.5) + 0.5;
    let f = at - o;
    let cx = catmull_rom(f.x);
    let cy = catmull_rom(f.y);
    let mid = vec2<f32>(cx.y + cx.z, cy.y + cy.z);
    let a = o - 1.0;
    let b = o + vec2<f32>(cx.z, cy.z) / mid;
    let e3 = o + 2.0;
    let c = (tap(a) * cx.x + tap(vec2<f32>(b.x, a.y)) * mid.x + tap(vec2<f32>(e3.x, a.y)) * cx.w) * cy.x +
            (tap(vec2<f32>(a.x, b.y)) * cx.x + tap(b) * mid.x + tap(vec2<f32>(e3.x, b.y)) * cx.w) * mid.y +
            (tap(vec2<f32>(a.x, e3.y)) * cx.x + tap(vec2<f32>(b.x, e3.y)) * mid.x + tap(e3) * cx.w) * cy.w;
    let d = clamp(size / vec2<f32>(f32(blit.out_width), f32(blit.out_height)), vec2<f32>(0.0), vec2<f32>(0.99));
    let n = tap(at - vec2<f32>(0.0, d.y));
    let s = tap(at + vec2<f32>(0.0, d.y));
    let w = tap(at - vec2<f32>(d.x, 0.0));
    let e = tap(at + vec2<f32>(d.x, 0.0));
    let mn = min(min(min(n, s), min(w, e)), c);
    let mx = max(max(max(n, s), max(w, e)), c);
    let amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3<f32>(0.0001)), vec3<f32>(0.0), vec3<f32>(1.0)));
    let k = -amp * SHARPNESS;
    return (c + (n + s + w + e) * k) / (1.0 + 4.0 * k);
}
)WGSL"
