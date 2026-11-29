package recompruntime

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

// TestPcmpstriMatchesX86 runs recomp_vpcmpistri_impl and recomp_vpcmpe_stri_impl
// (core/recomp_sse42.c) and the x86 PCMPISTRI/PCMPESTRI instructions under Rosetta 2 on the same
// operands for every imm8: ECX and CF/ZF/SF/OF must be identical. The operands come from a small
// alphabet (so that elements match, order and range-bound each other) with NULs at random places,
// and the explicit lengths include negative, oversized and extreme values.
func TestPcmpstriMatchesX86(t *testing.T) {
	if runtime.GOOS != "darwin" || runtime.GOARCH != "arm64" {
		t.Skip("needs an arm64 Mac with Rosetta 2 (x86 reference)")
	}
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	if err := exec.Command("arch", "-x86_64", "/usr/bin/true").Run(); err != nil {
		t.Skip("Rosetta 2 not installed")
	}

	// One record: a (16 bytes), b (16 bytes), eax, edx.
	const rec = 40
	r := rand.New(rand.NewPCG(3, 4))
	alphabet := []byte{0, 1, 2, 'a', 'b', '=', '/', 0x7f, 0x80, 0xfe, 0xff}
	lens := []int32{0, 1, 3, 7, 8, 9, 15, 16, 17, -1, -5, -8, -16, -17, 1 << 30, -1 << 31, 0x7fffffff}
	var in bytes.Buffer
	const n = 600
	for k := range n {
		var b [rec]byte
		for i := range 32 {
			b[i] = alphabet[r.IntN(len(alphabet))]
		}
		if k%3 == 0 { // mostly non-NUL operands: the length decides
			for i := range 32 {
				if b[i] == 0 {
					b[i] = 'a'
				}
			}
		}
		binary.LittleEndian.PutUint32(b[32:], uint32(lens[r.IntN(len(lens))]))
		binary.LittleEndian.PutUint32(b[36:], uint32(lens[r.IntN(len(lens))]))
		in.Write(b[:])
	}

	dir := t.TempDir()
	core, err := filepath.Abs("core")
	if err != nil {
		t.Fatal(err)
	}
	write := func(name, s string) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
		return p
	}
	// Both drivers: for each record and imm8, PCMPISTRI then PCMPESTRI; write ECX and the
	// flags (CF, ZF, SF, OF as bits 0-3) as one uint32 each.
	var fns strings.Builder
	for imm := range 256 {
		fmt.Fprintf(&fns, `static void f%d(const uint8_t *a, const uint8_t *b, uint32_t la, uint32_t lb, uint32_t *o) {
  uint32_t ecx; uint64_t fl;
  __asm__ volatile("movdqu (%%2), %%%%xmm0\n\tmovdqu (%%3), %%%%xmm1\n\tpcmpistri $%d, %%%%xmm1, %%%%xmm0\n\tpushfq\n\tpopq %%1"
                   : "=c"(ecx), "=r"(fl) : "r"(a), "r"(b) : "xmm0", "xmm1", "cc");
  o[0] = ecx; o[1] = flags(fl);
  __asm__ volatile("movdqu (%%2), %%%%xmm0\n\tmovdqu (%%3), %%%%xmm1\n\tpcmpestri $%d, %%%%xmm1, %%%%xmm0\n\tpushfq\n\tpopq %%1"
                   : "=c"(ecx), "=r"(fl) : "r"(a), "r"(b), "a"(la), "d"(lb) : "xmm0", "xmm1", "cc");
  o[2] = ecx; o[3] = flags(fl);
}
`, imm, imm, imm)
	}
	var table strings.Builder
	for imm := range 256 {
		fmt.Fprintf(&table, "f%d,", imm)
	}
	native := write("native.c", `#include <stdint.h>
#include <stdio.h>
static uint32_t flags(uint64_t f) {
  return (uint32_t)((f & 1) | (f >> 6 & 1) << 1 | (f >> 7 & 1) << 2 | (f >> 11 & 1) << 3);
}
`+fns.String()+`
static void (*const fs[256])(const uint8_t *, const uint8_t *, uint32_t, uint32_t, uint32_t *) = {`+table.String()+`};
int main(int argc, char **argv) {
  FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
  uint8_t r[40];
  while (fread(r, sizeof r, 1, in) == 1) {
    uint32_t la, lb;
    __builtin_memcpy(&la, r + 32, 4);
    __builtin_memcpy(&lb, r + 36, 4);
    for (int imm = 0; imm < 256; imm++) {
      uint32_t o[4];
      fs[imm](r, r + 16, la, lb, o);
      fwrite(o, sizeof o, 1, out);
    }
  }
  return fclose(out);
}
`)
	host := write("host.c", `#include "recomp_context.h"
#include <stdio.h>
#include <string.h>
static GuestContext ctx;
static uint32_t flags(void) { return ctx.cf | ctx.zf << 1 | ctx.sf << 2 | ctx.of << 3; }
int main(int argc, char **argv) {
  FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
  uint8_t r[40];
  while (fread(r, sizeof r, 1, in) == 1) {
    uint32_t la, lb;
    memcpy(&la, r + 32, 4);
    memcpy(&lb, r + 36, 4);
    for (int imm = 0; imm < 256; imm++) {
      uint32_t o[4];
      ctx.rcx = 0x5555555555555555ULL;
      recomp_vpcmpistri_impl(&ctx, r + 16, r, (uint8_t)imm);
      o[0] = (uint32_t)ctx.rcx; o[1] = flags();
      ctx.rax = 0xdead00000000ULL | la; /* only EAX and EDX count */
      ctx.rdx = 0xbeef00000000ULL | lb;
      recomp_vpcmpe_stri_impl(&ctx, r + 16, r, (uint8_t)imm);
      o[2] = (uint32_t)ctx.rcx; o[3] = flags();
      fwrite(o, sizeof o, 1, out);
    }
  }
  return fclose(out);
}
`)
	build := func(out string, args ...string) string {
		bin := filepath.Join(dir, out)
		args = append(args, "-o", bin)
		if o, err := exec.Command("clang", args...).CombinedOutput(); err != nil {
			t.Fatalf("clang %v: %v\n%s", args, err, o)
		}
		return bin
	}
	nativeBin := build("native", "-arch", "x86_64", "-msse4.2", "-O1", native)
	hostBin := build("host", "-arch", "arm64", "-O2", "-I", core, host, filepath.Join(core, "recomp_sse42.c"))
	inPath := write("in.bin", in.String())
	run := func(name string, cmd ...string) []byte {
		p := filepath.Join(dir, name)
		cmd = append(cmd, inPath, p)
		if o, err := exec.Command(cmd[0], cmd[1:]...).CombinedOutput(); err != nil {
			t.Fatalf("%v: %v\n%s", cmd, err, o)
		}
		b, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		if len(b) != n*256*16 {
			t.Fatalf("%s: %d bytes, want %d", name, len(b), n*256*16)
		}
		return b
	}
	want := run("native.out", "arch", "-x86_64", nativeBin)
	got := run("host.out", hostBin)
	rb := in.Bytes()
	bad := 0
	for k := range n {
		for imm := range 256 {
			o := (k*256 + imm) * 16
			for v, name := range []string{"pcmpistri", "pcmpestri"} {
				gi, wi := o+8*v, o+8*v
				g := [2]uint32{binary.LittleEndian.Uint32(got[gi:]), binary.LittleEndian.Uint32(got[gi+4:])}
				w := [2]uint32{binary.LittleEndian.Uint32(want[wi:]), binary.LittleEndian.Uint32(want[wi+4:])}
				if g != w {
					bad++
					if bad <= 20 {
						rec := rb[k*rec : (k+1)*rec]
						t.Errorf("%s imm %#02x a=%x b=%x eax=%d edx=%d: ecx/flags %d/%04b, x86 %d/%04b",
							name, imm, rec[:16], rec[16:32], int32(binary.LittleEndian.Uint32(rec[32:])),
							int32(binary.LittleEndian.Uint32(rec[36:])), g[0], g[1], w[0], w[1])
					}
				}
			}
		}
	}
	if bad > 0 {
		t.Fatalf("%d mismatches", bad)
	}
}
