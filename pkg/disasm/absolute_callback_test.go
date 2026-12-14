package disasm

import (
	"testing"

	"ps4-recomp/pkg/elfloader"

	"golang.org/x/arch/x86/x86asm"
)

func TestAbsoluteCallback(t *testing.T) {
	img := make([]byte, 128)
	copy(img[54:], []byte{0xc3, 0x66, 0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0, 0x85, 0xf6})
	d := &Disassembler{elf: &elfloader.LoadedELF{MemoryImage: img}, textEnd: 128}
	inst, err := x86asm.Decode([]byte{0xbe, 64, 0, 0, 0}, 64)
	if err != nil {
		t.Fatal(err)
	}
	if a := d.absoluteCallback(inst); a != 64 {
		t.Fatalf("missed aligned leaf: %x", a)
	}
	for _, v := range []int{0, 1, 16, 32, 63, 65, 96, 128} {
		inst.Args[1] = x86asm.Imm(v)
		if a := d.absoluteCallback(inst); a != 0 {
			t.Fatalf("unexpected callback for %d", v)
		}
	}
}
