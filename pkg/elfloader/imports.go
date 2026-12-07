package elfloader

import "encoding/binary"

// ImportClass identifies what supplies an imported symbol.
type ImportClass uint8

const (
	ImportHostShim ImportClass = iota
	ImportGuestExport
	ImportDefined
	ImportWeakNull
	ImportUnresolved
	ImportHostData
)

func (c ImportClass) String() string {
	switch c {
	case ImportHostShim:
		return "host-shim"
	case ImportGuestExport:
		return "guest-export"
	case ImportDefined:
		return "defined"
	case ImportWeakNull:
		return "weak-null"
	case ImportHostData:
		return "host-data"
	default:
		return "unresolved"
	}
}

// ImportBinding is the resolution of one relocation in LoadedELF.Relocations.
type ImportBinding struct {
	RelocationIndex int
	Value           uint64 // value written to the guest slot
	Shim            string
	Class           ImportClass
}

type guestImportTarget struct {
	addr  uint64
	class ImportClass
}

func importSlot(rel *Relocation, imageSize uint64) bool {
	if rel.SymName == "" || rel.Offset > imageSize || imageSize-rel.Offset < 8 {
		return false
	}
	switch rel.Type {
	case R_X86_64_JUMP_SLOT, R_X86_64_GLOB_DAT, R_X86_64_64:
		return true
	default:
		return false
	}
}

// ResolveImports computes the bindings without modifying the guest image. A nil
// lookupShim resolves only guest and host-data symbols.
func ResolveImports(main *LoadedELF, lookupShim func(string) (string, bool), companionExports ...[]Symbol) []ImportBinding {
	if main == nil {
		return nil
	}
	imageSize := uint64(len(main.MemoryImage))
	count := 0
	for i := range main.Relocations {
		if importSlot(&main.Relocations[i], imageSize) {
			count++
		}
	}
	if count == 0 {
		return nil
	}

	exportCount := 0
	for _, exports := range companionExports {
		exportCount += len(exports)
	}
	targets := make(map[string]guestImportTarget, exportCount)
	record := func(name string, target guestImportTarget) {
		if name == "" || target.addr == 0 {
			return
		}
		if _, exists := targets[name]; !exists || target.class == ImportGuestExport {
			targets[name] = target
		}
	}
	recordDynamic := func(sym Symbol, class ImportClass) {
		if sym.Name == "" || sym.Address == 0 {
			return
		}
		target := guestImportTarget{addr: sym.Address, class: class}
		record(sym.Name, target)
		if nid := NIDPrefix(sym.Name); nid != sym.Name {
			record(nid, target)
		}
		if canon, ok := ResolveNID(sym.Name); ok && canon != sym.Name {
			record(canon, target)
		}
	}
	for _, exports := range companionExports {
		for i := range exports {
			recordDynamic(exports[i], ImportGuestExport)
		}
	}
	for _, sym := range main.DynSymbols {
		recordDynamic(sym, ImportDefined)
	}
	for _, sym := range main.Symbols {
		record(sym.Name, guestImportTarget{addr: sym.Address, class: ImportDefined})
	}

	bindings := make([]ImportBinding, 0, count)
	for i := range main.Relocations {
		rel := &main.Relocations[i]
		if !importSlot(rel, imageSize) {
			continue
		}
		class, value, shim := resolveImport(main, rel, targets, lookupShim)
		bindings = append(bindings, ImportBinding{RelocationIndex: i, Value: value, Shim: shim, Class: class})
	}
	return bindings
}

func resolveImport(main *LoadedELF, rel *Relocation, targets map[string]guestImportTarget,
	lookupShim func(string) (string, bool)) (ImportClass, uint64, string) {
	jumpSlot := rel.Type == R_X86_64_JUMP_SLOT
	if jumpSlot {
		// Calls through known host functions use the GOT slot as their dispatch key.
		if lookupShim != nil {
			if shim, ok := lookupShim(rel.SymName); ok {
				return ImportHostShim, rel.Offset, shim
			}
		}
	} else if addr := main.HostDataSymbolAddr(rel.SymName); addr != 0 {
		return ImportHostData, addr + uint64(rel.Addend), ""
	}

	target, found := targets[rel.SymName]
	if !found {
		if nid := NIDPrefix(rel.SymName); nid != rel.SymName {
			target, found = targets[nid]
		}
	}
	if !found {
		if canon, ok := ResolveNID(rel.SymName); ok {
			target, found = targets[canon]
		}
	}
	if found {
		return target.class, target.addr + uint64(rel.Addend), ""
	}
	if rel.ResolvesToNull() {
		return ImportWeakNull, 0, ""
	}

	// An unresolved slot points at a dispatch key so the emitter can flag the
	// missing import. Function pointers in data can use the same key for a shim.
	value := rel.PltAddr
	if value == 0 {
		value = rel.Offset
	}
	if !jumpSlot && lookupShim != nil {
		if shim, ok := lookupShim(rel.SymName); ok {
			return ImportHostShim, value, shim
		}
	}
	return ImportUnresolved, value, ""
}

// ApplyImportBindings writes bindings computed for main to its guest slots.
func ApplyImportBindings(main *LoadedELF, bindings []ImportBinding) {
	for _, binding := range bindings {
		offset := main.Relocations[binding.RelocationIndex].Offset
		binary.LittleEndian.PutUint64(main.MemoryImage[offset:offset+8], binding.Value)
	}
}

// ResolveModuleRelocations patches guest and host-data symbols across the main
// image and linked companion modules.
func ResolveModuleRelocations(main *LoadedELF, companionExports []Symbol) error {
	ApplyImportBindings(main, ResolveImports(main, nil, companionExports))
	return nil
}
