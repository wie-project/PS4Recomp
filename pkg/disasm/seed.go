package disasm

import (
	"debug/elf"
	"encoding/binary"

	"ps4-recomp/pkg/elfloader"

	"golang.org/x/arch/x86/x86asm"
)

// SeedEntryPoints collects CFG roots from the ELF entry point, .init_array,
// and every STT_FUNC symbol. When the image is stripped (few function symbols),
// it also recovers pointers from relocations and read-only data.
func SeedEntryPoints(loaded *elfloader.LoadedELF, allSymbols bool) []uint64 {
	if loaded == nil {
		return nil
	}
	seen := make(map[uint64]struct{}, 256)
	var entries []uint64
	add := func(addr uint64) {
		if addr == 0 || !loaded.InExecutable(addr) || loaded.InData(addr) {
			return
		}
		if _, ok := seen[addr]; ok {
			return
		}
		seen[addr] = struct{}{}
		entries = append(entries, addr)
	}
	// Pointer relocations name function entries. When the target module carries unwind
	// extents, the entry has to be one of those starts, or a prologue in a gap between
	// them (code built without unwind tables; see codePointerEntry). Values read from
	// read-only data without a relocation are no such evidence: an integer there
	// collides with code addresses, so in unwind scope only extent starts count.
	// A PC-relative reloc addend is not a pointer and is ignored.
	addPtr := func(addr uint64, relocated bool) {
		if loaded.InUnwindScope(addr) && !relocated {
			if loaded.IsFuncEntry(addr) {
				add(addr)
			}
			return
		}
		if codePointerEntry(loaded, addr) {
			add(addr)
		}
	}

	add(loaded.EntryPoint)
	for _, addr := range loaded.InitArray {
		add(addr)
	}
	if mainSym, ok := loaded.SymbolByName["main"]; ok {
		add(mainSym.Address)
	}

	funcSyms := 0
	for _, sym := range loaded.Symbols {
		if sym.Type != elf.STT_FUNC || sym.Address == 0 {
			continue
		}
		if allSymbols || loaded.InExecutable(sym.Address) {
			add(sym.Address)
			funcSyms++
		}
	}

	// Relocations name function pointers (vtables, init, callbacks) even when
	// the symbol table is complete: static functions have no STT_FUNC dynsym.
	// The applied slot is the pointer. After a module bias the reloc addend
	// itself is stale, and a PC32 addend was never a virtual address.
	for _, rel := range loaded.Relocations {
		switch rel.Type {
		case elfloader.R_X86_64_RELATIVE, elfloader.R_X86_64_64:
		default:
			continue
		}
		if rel.Offset+8 > uint64(len(loaded.MemoryImage)) {
			continue
		}
		val := binary.LittleEndian.Uint64(loaded.MemoryImage[rel.Offset : rel.Offset+8])
		addPtr(val, true)
	}

	// Dense RO-segment scan recovers function pointer tables (vtables, relro)
	// that are not in the dynamic symbol table or relocation table.

	for _, seg := range loaded.Segments {
		if seg.Flags&elf.PF_X != 0 {
			continue
		}
		// Function-pointer tables live in read-only data (vtables, relro).
		// Writable segments are too noisy: integers collide with code addresses.
		if seg.Flags&elf.PF_W != 0 {
			continue
		}
		if seg.Memsz < 8 || seg.Vaddr+8 > uint64(len(loaded.MemoryImage)) {
			continue
		}
		end := seg.Vaddr + seg.Memsz
		if end > uint64(len(loaded.MemoryImage)) {
			end = uint64(len(loaded.MemoryImage))
		}
		for addr := seg.Vaddr; addr+8 <= end; addr += 8 {
			val := binary.LittleEndian.Uint64(loaded.MemoryImage[addr : addr+8])
			if val&3 != 0 {
				continue
			}
			addPtr(val, false)
		}
	}

	if allSymbols && len(loaded.FuncBounds) > 0 {
		for _, b := range loaded.FuncBounds {
			add(b.Start)
		}
	}

	return entries
}

// codePointerEntry reports whether an explicit code pointer (a pointer relocation or a
// RIP-relative address) names a function entry. In a module with unwind extents that is an
// extent start, or, in the gaps between extents that code built without unwind tables
// occupies, a plausible prologue; a pointer into an extent's middle is not an entry.
// Elsewhere only the prologue heuristic applies.
func codePointerEntry(loaded *elfloader.LoadedELF, addr uint64) bool {
	if loaded.InUnwindScope(addr) {
		if loaded.IsFuncEntry(addr) {
			return true
		}
		return loaded.InUnwindGap(addr) && looksLikeGapFuncStart(loaded.MemoryImage, addr)
	}
	return looksLikeFuncStart(loaded.MemoryImage, addr)
}

// looksLikeGapFuncStart is the entry test for an explicit pointer into the code between unwind
// extents: a prologue-like first instruction, or any valid one at the 16-byte alignment the
// compiler gives functions (a leaf can start with whatever its body needs, e.g. mov cl, [rdi+8]).
func looksLikeGapFuncStart(img []byte, addr uint64) bool {
	if addr&15 != 0 {
		return looksLikeFuncStart(img, addr)
	}
	if addr >= uint64(len(img)) {
		return false
	}
	inst, err := x86asm.Decode(img[addr:], 64)
	return err == nil && inst.Len != 0 && !isPrivileged(inst.Op)
}

func looksLikeFuncStart(img []byte, addr uint64) bool {
	if addr >= uint64(len(img)) || !prologueByte(img[addr]) {
		return false
	}
	inst, err := x86asm.Decode(img[addr:], 64)
	if err != nil || inst.Len == 0 || isPrivileged(inst.Op) {
		return false
	}
	return true
}

func prologueByte(b byte) bool {
	switch b {
	case 0x40, 0x41, 0x43, 0x44, 0x45, 0x48, 0x49, 0x4C, 0x4D, // REX prefixes
		0x53, 0x54, 0x55, 0x56, 0x57, // push
		0x89, 0x8B, // mov
		0xC3,             // ret
		0xE8, 0xE9, 0xEB, // call/jmp
		0xF3: // endbr64 / rep
		return true
	default:
		return false
	}
}
