// SPDX-License-Identifier: GPL-2.0-or-later
// Cases for the driver's GPU suite (rig.h, cases.mm of the suite; appended to cases.mm there): PS4_GNM_META_SLICES, and a
// unorm target read through an sRGB T#. Without the fix 8 of the 12 depth runs fail.
// ================================================================ fast clears of one slice of a depth array
static constexpr uint32_t kSliceW = 512, kSliceHtile = 0x4000; // bytes of HTILE per 512 x 512 slice
static Depth NewDepthArray(uint32_t slices) {
    Depth d;
    d.w = d.h = kSliceW;
    d.addr = Alloc((uint64_t)kSliceW * kSliceW * 4 * slices, 65536);
    d.htile = Alloc(kSliceHtile * slices, 65536);
    d.clear = 1;
    return d;
}
static Pm4& OnSlice(Pm4& p, const Target& t, const Depth& d, uint32_t slice) {
    p.State(&t, nullptr, &d);
    return p.Ctx(0xA002, {slice | slice << 13}); // DB_DEPTH_VIEW
}
// Fills the HTILE of one slice the way a title does it for one light's shadow map: a dispatch.
static void FillHtile(Pm4& p, const Depth& d, uint32_t slice, uint32_t slices = 1) {
    p.Cs(gcn::cs_fill, Cat({RawBuffer(d.htile + slice * kSliceHtile, slices * kSliceHtile), {0, 0}}))
        .Dispatch(slices * kSliceHtile / 256)
        .AcquireMem();
}
static void BoxOnSlice(Pm4& p, const Target& t, const Depth& d, uint32_t slice, uint32_t func, Color c, float z) {
    OnSlice(p, t, d, slice).DepthControl(func, true);
    Fill(p, t, c, z);
}
static void DepthSlices(uint32_t first, uint32_t count) {
    const Depth d = NewDepthArray(4);
    Target out[4];
    Pm4 p;
    for (uint32_t s = 0; s < 4; ++s) {
        out[s] = NewTarget(kSliceW, kSliceW);
        BoxOnSlice(p, out[s], d, s, 7, kRed, 0.2f); // near everywhere
    }
    p.Submit();
    Idle();
    p = {};
    FillHtile(p, d, first, count);
    for (uint32_t s = 0; s < 4; ++s) BoxOnSlice(p, out[s], d, s, 1, kGreen, 0.5f); // passes where the depth was cleared
    p.Submit();
    Idle();
    p = {};
    for (uint32_t s = 0; s < 4; ++s) {
        const bool cleared = s >= first && s < first + count;
        char what[64];
        snprintf(what, sizeof(what), "slice %u, %s", s, cleared ? "cleared" : "not cleared");
        ExpectAll(Read(out[s]), cleared ? kGreen : kRed, what);
    }
}
#define META_BOTH "PS4_GNM_METAL=3 PS4_GNM_META_SLICES=3", "PS4_GNM_METAL=4 PS4_GNM_META_SLICES=3"
CASE(depth_slice_0, "a dispatch that fills the HTILE of slice 0 clears slice 0 only", META_BOTH) { DepthSlices(0, 1); }
CASE(depth_slice_2, "a dispatch that fills the HTILE of slice 2 clears slice 2 only", META_BOTH) { DepthSlices(2, 1); }
CASE(depth_slices_1_2, "a dispatch that fills the HTILE of slices 1 and 2 clears both", META_BOTH) { DepthSlices(1, 2); }
CASE(depth_slices_all, "a dispatch that fills the whole HTILE clears every slice", META_BOTH) { DepthSlices(0, 4); }
CASE(depth_slice_first, "the same for a slice that was never drawn before", META_BOTH) {
    const Depth d = NewDepthArray(2);
    Target a = NewTarget(kSliceW, kSliceW), b = NewTarget(kSliceW, kSliceW);
    Pm4 p;
    Clear(p, a, kRed);
    Clear(p, b, kRed);
    FillHtile(p, d, 0);
    FillHtile(p, d, 1);
    BoxOnSlice(p, b, d, 1, 1, kGreen, 0.5f);
    BoxOnSlice(p, a, d, 0, 1, kGreen, 0.5f);
    p.Submit();
    ExpectAll(Read(b), kGreen, "slice 1");
    ExpectAll(Read(a), kGreen, "slice 0");
}
CASE(depth_clear_undrawn, "a depth buffer that was cleared and decompressed but not drawn reads as the clear value", META_BOTH) {
    Target out = NewTarget();
    Target t = NewTarget(kSliceW, kSliceW);
    const Depth d = NewDepthArray(1);
    Pm4 p;
    BoxOnSlice(p, t, d, 0, 7, kRed, 0.25f);
    FillHtile(p, d, 0);
    p.State(nullptr, nullptr, &d).NoPs();
    p.Ctx(0xA000, {0x60}).Ctx(0xA200, {0}); // DB_RENDER_CONTROL: depth and stencil decompress; no test
    DrawBox(p, Box(0, 0, kSliceW, kSliceW, kZero, 0.5f, kSliceW, kSliceW));
    p.Ctx(0xA000, {0}).AcquireMem();
    SampleAll(p, out, TSharp(d));
    p.Submit();
    const Image i = Read(out);
    CHECK(i.At(32, 32).r > 0.99f, "the depth reads %.3f, not the clear value 1", i.At(32, 32).r);
}

// A texture the GPU wrote as RGBA8 unorm, sampled through a T# that says sRGB (a light cookie): decoded.
static void SrgbSampled(bool stored) {
    Target a = NewTarget(), b = NewTarget(64, 64, true);
    Pm4 p;
    Clear(p, a, Color{0.5f, 0.5f, 0.5f, 1});
    p.AcquireMem();
    if (stored) p.Cs(gcn::cs_imgstore, Cat({TSharp(a), {0x3F000000, 0x3F000000, 0x3F000000, 0x3F800000}}), 8, 8).Dispatch(8, 8).AcquireMem();
    Words t = TSharp(a);
    t[1] = (t[1] & ~(15u << 26)) | 9u << 26; // NUM_FORMAT sRGB
    SampleAll(p, b, t);
    p.Submit();
    const float r = Read(b).At(32, 32).r;
    CHECK(r > 0.20f && r < 0.23f, "0.5 reads as %.3f, not 0.214", r);
}
CASE(srgb_sampled, "a unorm render target sampled through an sRGB T# is decoded", METAL_BOTH) { SrgbSampled(false); }
CASE(srgb_sampled_stored, "the same for an image a dispatch stored to", METAL_BOTH) { SrgbSampled(true); }
