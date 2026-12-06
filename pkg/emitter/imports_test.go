package emitter

import (
	"encoding/binary"
	"testing"

	"ps4-recomp/pkg/elfloader"
)

func TestImportBindingsAgree(t *testing.T) {
	const copyNID = "Q3VBxCXhUHs#A#A"
	const weakNID = "zzzzzzzzzzz#A#A"
	tests := []struct {
		name      string
		rel       elfloader.Relocation
		class     ImportClass
		report    ImportClass
		wantValue uint64
		wantShim  string
	}{
		{
			name: "host call takes precedence over PRX export",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_JUMP_SLOT, Offset: 0x10,
				PltAddr: 0x100, SymName: copyNID},
			class: ImportHostShim, report: ImportHostShim, wantValue: 0x10, wantShim: "shim_memcpy",
		},
		{
			name: "data slot uses the PRX export and its addend",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_64, Offset: 0x18,
				SymName: copyNID, Addend: 4},
			class: ImportGuestExport, report: ImportGuestExport, wantValue: 0x204,
		},
		{
			name: "host data takes precedence over PRX export",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_GLOB_DAT, Offset: 0x20,
				SymName: "in6addr_any", Addend: 8},
			class: elfloader.ImportHostData, report: ImportDefined, wantValue: 0x418,
		},
		{
			name: "local definition and negative addend",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_64, Offset: 0x28,
				SymName: "guest_data", Addend: -4},
			class: ImportDefined, report: ImportDefined, wantValue: 0x2fc,
		},
		{
			name: "data slot for a host function uses its dispatch key",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_GLOB_DAT, Offset: 0x30,
				SymName: "syscall"},
			class: ImportHostShim, report: ImportHostShim, wantValue: 0x30, wantShim: "shim_syscall",
		},
		{
			name: "weak plaintext without a definition resolves to null",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_JUMP_SLOT, Offset: 0x38,
				PltAddr: 0x110, SymName: "optional", WeakUndef: true},
			class: ImportWeakNull, report: ImportWeakNull,
		},
		{
			name: "weak NID without a definition reports an unresolved import",
			rel: elfloader.Relocation{Type: elfloader.R_X86_64_JUMP_SLOT, Offset: 0x40,
				PltAddr: 0x120, SymName: weakNID, WeakUndef: true},
			class: ImportUnresolved, report: ImportUnresolved, wantValue: 0x120, wantShim: unresolvedStubShim,
		},
	}
	loaded := &elfloader.LoadedELF{
		MemoryImage:  make([]byte, 0x1000),
		HostDataAddr: 0x400,
		ImportLibs:   map[uint16]string{0: "libExample"},
		Symbols:      []elfloader.Symbol{{Name: "guest_data", Address: 0x300}},
	}
	for _, tt := range tests {
		loaded.Relocations = append(loaded.Relocations, tt.rel)
	}
	modules := []GuestModule{{Exports: []elfloader.Symbol{
		{Name: elfloader.NIDPrefix(copyNID) + "#B#A", Address: 0x200},
		{Name: "in6addr_any", Address: 0x208},
	}}}
	bindings := ResolveImports(loaded, modules)
	report := NewHLEReport(loaded, bindings)
	if len(bindings) != len(tests) || len(report.Imports) != len(tests) {
		t.Fatalf("got %d bindings and %d reported imports for %d relocations", len(bindings), len(report.Imports), len(tests))
	}
	if got := binary.LittleEndian.Uint64(loaded.MemoryImage[0x10:]); got != 0 {
		t.Fatalf("analysis changed the guest GOT: %#x", got)
	}
	elfloader.ApplyImportBindings(loaded, bindings)
	em := NewAsmEmitter(loaded, nil, nil, bindings)
	syscalls := ImportShimMap(loaded, bindings, "shim_syscall")
	if len(syscalls) != 1 || syscalls[0x30] != "shim_syscall" {
		t.Errorf("syscall bindings = %v", syscalls)
	}
	for i, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			binding := bindings[i]
			if binding.RelocationIndex != i || binding.Class != tt.class {
				t.Fatalf("binding = %+v, want relocation %d and %v", binding, i, tt.class)
			}
			if got := binary.LittleEndian.Uint64(loaded.MemoryImage[tt.rel.Offset:]); got != tt.wantValue {
				t.Errorf("GOT = %#x, want %#x", got, tt.wantValue)
			}
			for _, addr := range []uint64{tt.rel.Offset, tt.rel.PltAddr} {
				if addr != 0 && em.shimMap[addr] != tt.wantShim {
					t.Errorf("dispatch at %#x = %q, want %q", addr, em.shimMap[addr], tt.wantShim)
				}
			}
			for _, imp := range report.Imports {
				if imp.Name == tt.rel.SymName && imp.Class == tt.report && imp.Shim == binding.Shim {
					return
				}
			}
			t.Errorf("report is missing %q (%v)", tt.rel.SymName, tt.report)
		})
	}
	if imp := em.unresolved[0x120]; imp.nid != elfloader.NIDPrefix(weakNID) || imp.lib != "libExample" {
		t.Errorf("unresolved diagnostic = %+v", imp)
	}
}
