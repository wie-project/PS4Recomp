package elfloader

import (
	"encoding/binary"
	"os"
	"slices"
	"testing"
)

func TestHelloWorldUnwindBounds(t *testing.T) {
	loaded, err := LoadELF("../../hello_world.elf")
	if err != nil {
		t.Fatal(err)
	}
	if len(loaded.FuncBounds) < 4000 {
		t.Fatalf("unwind functions = %d, want thousands", len(loaded.FuncBounds))
	}
	if !loaded.IsFuncEntry(0x20) {
		t.Fatal("0x20 is the first FDE entry")
	}
	if got := loaded.CodeCeiling(0x20); got != 0x51 {
		t.Fatalf("ceiling(0x20) = %#x, want %#x", got, uint64(0x51))
	}
	if loaded.InData(0x20) {
		t.Fatal("function entry marked as unwind data")
	}
	if !loaded.InData(0xd1178) {
		t.Fatal(".eh_frame was not marked as data")
	}
	// A gap between extents stops at the next function, not at the RX end.
	if ceil := loaded.CodeCeiling(0x51); ceil == 0 || ceil > loaded.FuncBounds[0].End+0x100000 {
		t.Fatalf("gap ceiling = %#x", ceil)
	}
}

func TestSyntheticEHFrame(t *testing.T) {
	const (
		fn      = 0x40
		fnSize  = 3
		frame   = 0x100
		hdr     = 0x200
		hdrSize = 16
	)
	img := make([]byte, 0x300)
	// CIE: length covers id..encoding.
	cie := []byte{
		0, 0, 0, 0, // length patched
		0, 0, 0, 0, // CIE id
		1,
		'z', 'R', 0,
		1,    // code alignment
		0x78, // data alignment -8
		16,   // return register
		1,    // augmentation length
		0x1b, // pcrel | sdata4
	}
	binary.LittleEndian.PutUint32(cie[0:], uint32(len(cie)-4))
	copy(img[frame:], cie)
	fdeAt := frame + len(cie)
	fde := []byte{
		0, 0, 0, 0, // length patched
		0, 0, 0, 0, // CIE pointer patched
		0, 0, 0, 0, // pc_begin
		fnSize, 0, 0, 0,
		0, // augmentation length
	}
	binary.LittleEndian.PutUint32(fde[0:], uint32(len(fde)-4))
	ciePtrField := fdeAt + 4
	binary.LittleEndian.PutUint32(fde[4:], uint32(ciePtrField-frame))
	pcField := fdeAt + 8
	pcRel := int32(fn - pcField)
	binary.LittleEndian.PutUint32(fde[8:], uint32(pcRel))
	copy(img[fdeAt:], fde)
	// terminator
	// already zero

	img[hdr] = 1
	img[hdr+1] = 0x1b
	img[hdr+2] = 0x03
	img[hdr+3] = 0x3b
	frameRel := int32(frame - (hdr + 4))
	binary.LittleEndian.PutUint32(img[hdr+4:], uint32(frameRel))
	binary.LittleEndian.PutUint32(img[hdr+8:], 1)

	loaded := &LoadedELF{MemoryImage: img}
	if !parseEHFrameHdr(loaded, hdr, hdrSize, 0) {
		t.Fatal("parse failed")
	}
	if len(loaded.FuncBounds) != 1 {
		t.Fatalf("bounds = %+v", loaded.FuncBounds)
	}
	if loaded.FuncBounds[0].Start != fn || loaded.FuncBounds[0].End != fn+fnSize {
		t.Fatalf("bound = %#x-%#x", loaded.FuncBounds[0].Start, loaded.FuncBounds[0].End)
	}
	if !loaded.InData(frame) || !loaded.InData(hdr) || loaded.InData(fn) {
		t.Fatalf("data ranges = %+v", loaded.DataRanges)
	}
}

func TestUnwindOnEbootFromEnv(t *testing.T) {
	path := os.Getenv("PS4RECOMP_EBOOT")
	if path == "" {
		t.Skip("PS4RECOMP_EBOOT not set")
	}
	loaded, err := LoadELF(path)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("entry=%#x unwind=%d landing pads=%d data=%d exec=%d image=%dMB",
		loaded.EntryPoint, len(loaded.FuncBounds), len(loaded.LandingPads), len(loaded.DataRanges),
		len(loaded.ExecRanges), len(loaded.MemoryImage)>>20)
	for i, r := range loaded.DataRanges {
		t.Logf("data[%d] %#x-%#x (%dKB)", i, r.Start, r.End, (r.End-r.Start)>>10)
	}
	if len(loaded.FuncBounds) < 100000 {
		t.Fatalf("unwind functions = %d", len(loaded.FuncBounds))
	}
	if loaded.InData(loaded.EntryPoint) {
		t.Fatal("entry point falls in unwind data")
	}
	if !loaded.IsFuncEntry(loaded.EntryPoint) && loaded.CodeCeiling(loaded.EntryPoint) == 0 {
		t.Fatalf("entry %#x is not covered by an unwind extent", loaded.EntryPoint)
	}
	t.Logf("entry ceiling=%#x first=%#x-%#x last=%#x-%#x",
		loaded.CodeCeiling(loaded.EntryPoint),
		loaded.FuncBounds[0].Start, loaded.FuncBounds[0].End,
		loaded.FuncBounds[len(loaded.FuncBounds)-1].Start, loaded.FuncBounds[len(loaded.FuncBounds)-1].End)
}

func TestApplyBiasShiftsUnwind(t *testing.T) {
	l := &LoadedELF{
		MemoryImage: make([]byte, 0x2000),
		MinVAddr:    0x1000,
		MaxVAddr:    0x2000,
		FuncBounds:  []AddrRange{{Start: 0x1000, End: 0x1010}},
		DataRanges:  []AddrRange{{Start: 0x1800, End: 0x1900}},
	}
	if err := l.ApplyBias(0x5000); err != nil {
		t.Fatal(err)
	}
	if l.FuncBounds[0].Start != 0x6000 || l.FuncBounds[0].End != 0x6010 {
		t.Fatalf("bounds = %+v", l.FuncBounds)
	}
	if l.DataRanges[0].Start != 0x6800 || l.DataRanges[0].End != 0x6900 {
		t.Fatalf("data = %+v", l.DataRanges)
	}
}

// TestLSDALandingPads: the call-site table of an FDE's LSDA names the function's landing pads
// (LPStart defaults to the function start; zero landing pad fields are call sites without
// one), in both ULEB128 and udata4 call-site encodings; WalkEHFrame returns them and
// LandingPadsIn selects a function's.
func TestLSDALandingPads(t *testing.T) {
	const (
		fn1   = 0x40
		fn2   = 0x80
		frame = 0x100
		lsda1 = 0x200
		lsda2 = 0x240
	)
	img := make([]byte, 0x300)
	cie := []byte{
		0, 0, 0, 0, // length patched
		0, 0, 0, 0, // CIE id
		1,
		'z', 'L', 'R', 0,
		1,    // code alignment
		0x78, // data alignment -8
		16,   // return register
		2,    // augmentation length
		0x1b, // LSDA: pcrel | sdata4
		0x1b, // FDE: pcrel | sdata4
	}
	binary.LittleEndian.PutUint32(cie[0:], uint32(len(cie)-4))
	copy(img[frame:], cie)
	pos := frame + len(cie)
	addFDE := func(fn, size, lsda int) {
		fde := make([]byte, 21)
		binary.LittleEndian.PutUint32(fde[0:], uint32(len(fde)-4))
		binary.LittleEndian.PutUint32(fde[4:], uint32(pos+4-frame))
		binary.LittleEndian.PutUint32(fde[8:], uint32(int32(fn-(pos+8))))
		binary.LittleEndian.PutUint32(fde[12:], uint32(size))
		fde[16] = 4 // augmentation length: the LSDA pointer
		binary.LittleEndian.PutUint32(fde[17:], uint32(int32(lsda-(pos+17))))
		copy(img[pos:], fde)
		pos += len(fde)
	}
	addFDE(fn1, 0x30, lsda1)
	addFDE(fn2, 0x40, lsda2)
	// fn1: LPStart omitted, a type table, ULEB128 call sites: [0,4) -> 0x20, [4,8) none,
	// [8,0xc) -> 0x28.
	copy(img[lsda1:], []byte{0xff, 0x9b, 0x10, 0x01, 12, 0, 4, 0x20, 1, 4, 4, 0, 0, 8, 4, 0x28, 0})
	// fn2: udata4 call sites: [0,0x10) -> 0x30.
	copy(img[lsda2:], []byte{0xff, 0xff, 0x03, 13, 0, 0, 0, 0, 0x10, 0, 0, 0, 0x30, 0, 0, 0, 0})

	end, bounds, pads := WalkEHFrame(img, frame, uint64(len(img)))
	if end != uint64(pos+4) || len(bounds) != 2 {
		t.Fatalf("end = %#x, bounds = %+v", end, bounds)
	}
	l := &LoadedELF{LandingPads: normalizePads(pads)}
	if want := []uint64{fn1 + 0x20, fn1 + 0x28, fn2 + 0x30}; !slices.Equal(l.LandingPads, want) {
		t.Fatalf("landing pads = %#x, want %#x", l.LandingPads, want)
	}
	if got := l.LandingPadsIn(fn2, fn2+0x40); !slices.Equal(got, []uint64{fn2 + 0x30}) {
		t.Fatalf("LandingPadsIn(fn2) = %#x", got)
	}
	if got := l.LandingPadsIn(fn1, fn1+0x28); !slices.Equal(got, []uint64{fn1 + 0x20}) {
		t.Fatalf("LandingPadsIn(fn1, end at a pad) = %#x", got)
	}
}
