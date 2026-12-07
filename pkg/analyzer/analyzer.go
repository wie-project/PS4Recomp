package analyzer

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"ps4-recomp/pkg/disasm"
	"ps4-recomp/pkg/elfloader"
	"ps4-recomp/pkg/emitter"
	"ps4-recomp/pkg/lifter"

	"golang.org/x/arch/x86/x86asm"
)

// OpcodeFrequency tracks an opcode and its usage count.
type OpcodeFrequency struct {
	Op    x86asm.Op
	Name  string
	Count int
}

// AnalysisReport contains statistics about instruction support for a binary.
type AnalysisReport struct {
	BinaryPath          string
	BinarySize          int64
	SeedCount           int
	FunctionCount       int
	TotalInstructions   int
	SupportedCount      int
	UnsupportedCount    int
	CoveragePercent     float64
	UniqueOpcodes       int
	SupportedUniqueOps  int
	MissingUniqueOps    int
	MissingOpcodes      []OpcodeFrequency
	TopSupportedOpcodes []OpcodeFrequency
	HLE                 *emitter.HLEReport
	UnwindFunctions     int
	DataRanges          int
	CapHits             int
	CapHitDetails       []disasm.CapHitInfo
	PrivilegedStops     int
}

// AnalyzeBinary recovers the reachable CFG (the same seeding the recompiler uses)
// and checks each lifted instruction against the opcode registry.
func AnalyzeBinary(path string) (*AnalysisReport, error) {
	return AnalyzeBinarySeeded(path, false)
}

// AnalyzeBinarySeeded is AnalyzeBinary with an explicit all-symbols seed.
func AnalyzeBinarySeeded(path string, allSymbols bool) (*AnalysisReport, error) {
	fi, err := os.Stat(path)
	if err != nil {
		return nil, fmt.Errorf("failed to stat binary: %w", err)
	}

	loaded, err := elfloader.LoadELF(path)
	if err != nil {
		return nil, fmt.Errorf("failed to load ELF: %w", err)
	}

	d, err := disasm.NewDisassembler(loaded)
	if err != nil {
		return nil, fmt.Errorf("failed to initialize disassembler: %w", err)
	}
	d.SkipFlagLiveness = true
	entries := disasm.SeedEntryPoints(loaded, allSymbols)

	opCounts := make(map[x86asm.Op]int)
	missingCounts := make(map[x86asm.Op]int)
	totalInsts := 0
	supportedInsts := 0
	unsupportedInsts := 0
	functionCount := 0

	visited := make(map[uint64]bool, len(entries)*2)
	queue := make([]uint64, 0, len(entries)*2)
	for _, addr := range entries {
		if addr == 0 || !d.InCode(addr) || visited[addr] {
			continue
		}
		visited[addr] = true
		queue = append(queue, addr)
	}
	seedCount := len(queue)

	refs := elfloader.DiscoverCompanionModules(path, "", loaded.MemoryImage)
	var modules []emitter.GuestModule
	for _, ref := range refs {
		mod, err := elfloader.LoadELF(ref.Path)
		if err != nil {
			continue
		}
		modules = append(modules, emitter.GuestModule{
			FileName: mod.FileName,
			Aliases:  ref.Aliases,
			Exports:  mod.ExportedFunctions(),
		})
	}

	bindings := emitter.ResolveImports(loaded, modules)
	hle := emitter.NewHLEReport(loaded, bindings)
	syscallShims := emitter.ImportShimMap(loaded, bindings, "shim_syscall")

	// Support means the lifter lowers the instruction to real code: the same call the emitter
	// makes. A separate opcode whitelist drifts from it.
	l := lifter.NewArm64Lifter(nil)
	var lifted []string

	for head := 0; head < len(queue); head++ {
		if head == 0 || head%10000 == 0 || head == len(queue)-1 {
			fmt.Fprintf(os.Stderr, "[*] Progress: %d / %d functions analyzed (Queue capacity: %d)\n",
				head, functionCount, len(queue))
		}
		fn, calls, err := d.DisasmFunction(queue[head])
		if err != nil || fn == nil {
			continue
		}
		functionCount++
		for _, b := range fn.Blocks {
			hle.ObserveBlock(b.Insts, syscallShims)
			l.ResetFlags()
			for _, inst := range b.Insts {
				op := inst.Inst.Op
				opCounts[op]++
				totalInsts++
				before := l.UnsupportedCount()
				var liftErr error
				lifted, liftErr = l.LiftInstructionToBuf(inst, inst.Address+uint64(inst.Inst.Len), fn, lifted[:0])
				if liftErr == nil && l.UnsupportedCount() == before {
					supportedInsts++
				} else {
					unsupportedInsts++
					missingCounts[op]++
				}
			}
		}
		for _, target := range calls {
			if target == 0 || !d.InCode(target) || visited[target] {
				continue
			}
			visited[target] = true
			queue = append(queue, target)
		}
	}

	coverage := 0.0
	if totalInsts > 0 {
		coverage = (float64(supportedInsts) / float64(totalInsts)) * 100.0
	}

	var missingFreqs []OpcodeFrequency
	for op, count := range missingCounts {
		missingFreqs = append(missingFreqs, OpcodeFrequency{
			Op:    op,
			Name:  op.String(),
			Count: count,
		})
	}
	sort.Slice(missingFreqs, func(i, j int) bool {
		if missingFreqs[i].Count == missingFreqs[j].Count {
			return missingFreqs[i].Name < missingFreqs[j].Name
		}
		return missingFreqs[i].Count > missingFreqs[j].Count
	})

	var supportedFreqs []OpcodeFrequency
	for op, count := range opCounts {
		if missingCounts[op] < count {
			supportedFreqs = append(supportedFreqs, OpcodeFrequency{
				Op:    op,
				Name:  op.String(),
				Count: count - missingCounts[op],
			})
		}
	}
	sort.Slice(supportedFreqs, func(i, j int) bool {
		return supportedFreqs[i].Count > supportedFreqs[j].Count
	})

	return &AnalysisReport{
		BinaryPath:          path,
		BinarySize:          fi.Size(),
		SeedCount:           seedCount,
		FunctionCount:       functionCount,
		TotalInstructions:   totalInsts,
		SupportedCount:      supportedInsts,
		UnsupportedCount:    unsupportedInsts,
		CoveragePercent:     coverage,
		UniqueOpcodes:       len(opCounts),
		SupportedUniqueOps:  len(supportedFreqs),
		MissingUniqueOps:    len(missingFreqs),
		MissingOpcodes:      missingFreqs,
		TopSupportedOpcodes: supportedFreqs,
		HLE:                 hle,
		UnwindFunctions:     len(loaded.FuncBounds),
		DataRanges:          len(loaded.DataRanges),
		CapHits:             d.CapHits,
		CapHitDetails:       d.CapHitDetails,
		PrivilegedStops:     d.PrivilegedStops,
	}, nil
}

// SummaryString formats the analysis report into a human-readable text document.
func (r *AnalysisReport) SummaryString() string {
	var sb strings.Builder
	sb.WriteString("===================================================================\n")
	sb.WriteString("  PS4 Binary Reachable CFG Instruction Coverage Analysis\n")
	sb.WriteString("===================================================================\n")
	fmt.Fprintf(&sb, "Binary File:            %s\n", filepath.Base(r.BinaryPath))
	fmt.Fprintf(&sb, "Binary Size:            %.2f MB (%d bytes)\n", float64(r.BinarySize)/(1024*1024), r.BinarySize)
	fmt.Fprintf(&sb, "CFG Seeds:              %d\n", r.SeedCount)
	fmt.Fprintf(&sb, "Unwind Functions:       %d\n", r.UnwindFunctions)
	fmt.Fprintf(&sb, "Unwind Data Ranges:     %d\n", r.DataRanges)
	fmt.Fprintf(&sb, "Reachable Functions:    %d\n", r.FunctionCount)
	fmt.Fprintf(&sb, "Decode Cap Hits:        %d\n", r.CapHits)
	fmt.Fprintf(&sb, "Privileged Stops:       %d\n", r.PrivilegedStops)
	fmt.Fprintf(&sb, "Total Disassembled:     %d instructions\n", r.TotalInstructions)
	fmt.Fprintf(&sb, "Unique Opcodes:         %d\n", r.UniqueOpcodes)
	fmt.Fprintf(&sb, "Supported by Lifter:    %d instructions (%.2f%%)\n", r.SupportedCount, r.CoveragePercent)
	fmt.Fprintf(&sb, "Missing / Unsupported:  %d instructions (%.2f%%)\n", r.UnsupportedCount, 100.0-r.CoveragePercent)
	fmt.Fprintf(&sb, "Missing Unique Opcodes: %d\n", r.MissingUniqueOps)

	if len(r.MissingOpcodes) > 0 {
		sb.WriteString("\n-------------------------------------------------------------------\n")
		sb.WriteString("  Missing Instructions Requiring Lifter Implementation\n")
		sb.WriteString("-------------------------------------------------------------------\n")
		sb.WriteString("  Rank  Opcode                  Occurrences   Percentage\n")
		sb.WriteString("  -----------------------------------------------------------------\n")
		limit := 500
		for i, m := range r.MissingOpcodes {
			pct := 0.0
			if r.TotalInstructions > 0 {
				pct = (float64(m.Count) / float64(r.TotalInstructions)) * 100.0
			}
			fmt.Fprintf(&sb, "  [%-2d]  %-22s  %-12d  (%.3f%%)\n", i+1, m.Name, m.Count, pct)
			if i+1 >= limit {
				rest := len(r.MissingOpcodes) - limit
				if rest > 0 {
					fmt.Fprintf(&sb, "  ... and %d more missing opcodes\n", rest)
				}
				break
			}
		}
	} else {
		sb.WriteString("\nAll reachable instructions in this binary are supported by the lifter.\n")
	}

	if len(r.CapHitDetails) > 0 {
		sb.WriteString("\n-------------------------------------------------------------------\n")
		sb.WriteString("  Decode Safety Cap Hits\n")
		sb.WriteString("-------------------------------------------------------------------\n")
		for _, hit := range r.CapHitDetails {
			fmt.Fprintf(&sb, "  - %s (0x%x): %s at PC 0x%x (%d insts decoded)\n",
				hit.Name, hit.EntryAddr, hit.Reason, hit.PC, hit.InstCount)
		}
	}

	if r.HLE != nil {
		sb.WriteString("\n-------------------------------------------------------------------\n")
		sb.WriteString("  Host shims, imported symbols, and recovered syscalls\n")
		sb.WriteString("-------------------------------------------------------------------\n")
		sb.WriteString(r.HLE.ImportSummary())
		sb.WriteString(r.HLE.SyscallSummary())
	}

	return sb.String()
}
