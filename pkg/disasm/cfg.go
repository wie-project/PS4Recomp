package disasm

import (
	"debug/elf"
	"fmt"
	"slices"
	"strings"

	"ps4-recomp/pkg/elfloader"

	"golang.org/x/arch/x86/x86asm"
)

// Instruction wraps x86asm.Inst with its guest address.
type Instruction struct {
	Address   uint64
	Inst      x86asm.Inst
	SkipFlags bool
	// CarryDead / OverflowDead: CF / OF cannot be read after this instruction before being
	// redefined, in this block or any successor (see carry_liveness.go). False is the
	// conservative default.
	CarryDead    bool
	OverflowDead bool
}

// BasicBlock represents a straight-line sequence of instructions.
type BasicBlock struct {
	StartAddr uint64
	EndAddr   uint64 // Address of the next instruction after the last one
	Insts     []Instruction
	Succs     []uint64 // Successor block start addresses
}

// Function represents a discovered guest function composed of basic blocks.
type Function struct {
	Name       string
	EntryAddr  uint64
	EndAddr    uint64
	Blocks     map[uint64]*BasicBlock
	BlockOrder []uint64            // Topologically or address-sorted block start addresses
	JumpTables map[uint64][]uint64 // Map of indirect jump PC -> target addresses
	// UsesYmm: some instruction names a YMM register. Only then can a YMM upper half be live
	// inside the function (they are caller-saved), so only then must the lifter keep the upper
	// halves it uses as scratch registers.
	UsesYmm bool
}

// CapHitInfo records diagnostic information about a function decode that hit safety caps.
type CapHitInfo struct {
	EntryAddr uint64
	Name      string
	Reason    string
	PC        uint64
	InstCount int
}

// Disassembler performs CFG recovery and reachability analysis.
type Disassembler struct {
	elf       *elfloader.LoadedELF
	textStart uint64
	textEnd   uint64

	Functions map[uint64]*Function
	Blocks    map[uint64]*BasicBlock

	// SkipFlagLiveness omits dead-flag analysis. The opcode coverage analyzer
	// uses this; the recompiler leaves it false so SkipFlags stays accurate.
	SkipFlagLiveness bool

	// funcSymAddrs is the sorted unique set of STT_FUNC addresses, used to
	// bound jump-table recovery when a function has no symbol size.
	funcSymAddrs []uint64

	// relocAddends is the sorted unique set of positive relocation addends. A function only
	// needs the addends inside its own extent as block leaders, so it binary-searches this
	// index instead of scanning every relocation of the module for every function.
	relocAddends []uint64

	// noReturnAddrs contains PLT, GOT, and symbol addresses for functions that never return
	// (e.g. abort, exit, __stack_chk_fail, __cxa_throw).
	noReturnAddrs map[uint64]bool

	// CapHits counts functions whose decode stopped on the safety cap
	// (maxFnInsts) rather than on control flow or an unwind bound.
	CapHits int
	// CapHitDetails records diagnostic records for every function that hit a safety cap.
	CapHitDetails []CapHitInfo
	// PrivilegedStops counts user-mode-illegal opcodes that ended a block.
	// Those bytes are data decoded on the wrong boundary.
	PrivilegedStops int

	// pendingData holds jump-table bytes for the function currently being
	// decoded. The ranges are dropped with the function: keeping them would
	// hide a later entry on the second disassembly pass.
	pendingData []elfloader.AddrRange
}

// NewDisassembler creates a new disassembler for the given loaded ELF.
func NewDisassembler(loaded *elfloader.LoadedELF) (*Disassembler, error) {
	start, end := executableBounds(loaded)
	if start >= end {
		return nil, fmt.Errorf("ELF has no executable mapped segments")
	}

	return &Disassembler{
		elf:           loaded,
		textStart:     start,
		textEnd:       end,
		Functions:     make(map[uint64]*Function, 1024),
		Blocks:        make(map[uint64]*BasicBlock, 4096),
		funcSymAddrs:  collectFuncSymAddrs(loaded),
		relocAddends:  collectRelocAddends(loaded),
		noReturnAddrs: collectNoReturnAddrs(loaded),
	}, nil
}

// Clone returns a disassembler over the same module with the immutable indexes shared and
// fresh decode state. Independent decoders may run functions concurrently this way.
func (d *Disassembler) Clone() *Disassembler {
	if d == nil {
		return nil
	}
	return &Disassembler{
		elf:              d.elf,
		textStart:        d.textStart,
		textEnd:          d.textEnd,
		Functions:        make(map[uint64]*Function, 1024),
		Blocks:           make(map[uint64]*BasicBlock, 4096),
		SkipFlagLiveness: d.SkipFlagLiveness,
		funcSymAddrs:     d.funcSymAddrs,
		relocAddends:     d.relocAddends,
		noReturnAddrs:    d.noReturnAddrs,
	}
}

func collectRelocAddends(loaded *elfloader.LoadedELF) []uint64 {
	if loaded == nil || len(loaded.Relocations) == 0 {
		return nil
	}
	addrs := make([]uint64, 0, len(loaded.Relocations))
	for _, rel := range loaded.Relocations {
		if rel.Addend > 0 {
			addrs = append(addrs, uint64(rel.Addend))
		}
	}
	slices.Sort(addrs)
	return slices.Compact(addrs)
}

func collectFuncSymAddrs(loaded *elfloader.LoadedELF) []uint64 {
	if loaded == nil || len(loaded.Symbols) == 0 {
		return nil
	}
	seen := make(map[uint64]struct{}, 256)
	addrs := make([]uint64, 0, 256)
	for _, s := range loaded.Symbols {
		if s.Type != elf.STT_FUNC || s.Address == 0 {
			continue
		}
		if _, ok := seen[s.Address]; ok {
			continue
		}
		seen[s.Address] = struct{}{}
		addrs = append(addrs, s.Address)
	}
	slices.Sort(addrs)
	return addrs
}

var knownNoReturnNames = map[string]struct{}{
	"abort":                 {},
	"exit":                  {},
	"quick_exit":            {},
	"__stack_chk_fail":      {},
	"__cxa_throw":           {},
	"__cxa_rethrow":         {},
	"__cxa_pure_virtual":    {},
	"__cxa_deleted_virtual": {},
	"sceKernelExitProcess":  {},
	"__assert_fail":         {},
	"__assert_rtn":          {},
	"panic":                 {},
	"pthread_exit":          {},
	"scePthreadExit":        {},
}

func isNoReturnName(name string) bool {
	if _, ok := knownNoReturnNames[name]; ok {
		return true
	}
	clean := strings.TrimLeft(name, "_")
	if _, ok := knownNoReturnNames[clean]; ok {
		return true
	}
	if _, ok := knownNoReturnNames["__"+clean]; ok {
		return true
	}
	return false
}

func collectNoReturnAddrs(loaded *elfloader.LoadedELF) map[uint64]bool {
	if loaded == nil {
		return nil
	}
	out := make(map[uint64]bool)
	check := func(name string, addr uint64) {
		if addr == 0 || name == "" {
			return
		}
		if isNoReturnName(name) {
			out[addr] = true
			return
		}
		if resolved, ok := elfloader.ResolveNID(name); ok {
			if isNoReturnName(resolved) {
				out[addr] = true
			}
		}
	}
	for _, s := range loaded.Symbols {
		check(s.Name, s.Address)
	}
	for _, rel := range loaded.Relocations {
		if rel.PltAddr != 0 {
			check(rel.SymName, rel.PltAddr)
		}
		check(rel.SymName, rel.Offset)
	}
	return out
}

func (d *Disassembler) isNoReturn(addr uint64) bool {
	if d == nil || len(d.noReturnAddrs) == 0 {
		return false
	}
	return d.noReturnAddrs[addr]
}

// functionEnd is the exclusive upper bound for bytes that belong to the
// function at entry. A symbol size, an .eh_frame extent, and the next known
// function start each tighten it. The fallback is the end of executable memory.
func (d *Disassembler) functionEnd(entry, size uint64) uint64 {
	end := d.textEnd
	if size > 0 && entry+size < end {
		end = entry + size
	}
	if d.elf != nil {
		if ceil := d.elf.CodeCeiling(entry); ceil > entry && ceil < end {
			end = ceil
		}
	}
	n := len(d.funcSymAddrs)
	i, found := slices.BinarySearch(d.funcSymAddrs, entry)
	if found {
		i++
	}
	if i < n && d.funcSymAddrs[i] > entry && d.funcSymAddrs[i] < end {
		end = d.funcSymAddrs[i]
	}
	return end
}

func executableBounds(loaded *elfloader.LoadedELF) (uint64, uint64) {
	if loaded == nil {
		return 0, 0
	}
	if len(loaded.ExecRanges) > 0 {
		start := loaded.ExecRanges[0].Start
		end := loaded.ExecRanges[0].End
		for _, r := range loaded.ExecRanges[1:] {
			if r.Start < start {
				start = r.Start
			}
			if r.End > end {
				end = r.End
			}
		}
		return start, end
	}
	if textSec, ok := loaded.Sections[".text"]; ok && textSec.Size > 0 {
		return textSec.Addr, textSec.Addr + textSec.Size
	}
	return 0, 0
}

// InCode reports whether addr is a guest instruction boundary the CFG may enter.
func (d *Disassembler) InCode(addr uint64) bool {
	return d.inCode(addr)
}

func (d *Disassembler) inCode(addr uint64) bool {
	if d == nil || d.elf == nil {
		return false
	}
	if addr >= uint64(len(d.elf.MemoryImage)) {
		return false
	}
	exec := addr >= d.textStart && addr < d.textEnd
	if len(d.elf.ExecRanges) > 0 {
		exec = d.elf.InExecutable(addr)
	}
	if !exec || d.elf.InData(addr) || pendingRangeHas(d.pendingData, addr) {
		return false
	}
	return true
}

func pendingRangeHas(rs []elfloader.AddrRange, addr uint64) bool {
	for _, r := range rs {
		if addr >= r.Start && addr < r.End {
			return true
		}
	}
	return false
}

// noteData records [start, end) as bytes the decoder must not enter: the extent of a
// jump table whose length is proven. Compilers place such tables inside the function
// (between its code and the end of its symbol and unwind extent), so an extent inside an
// unwind function is still data. The ranges hold only while the current function is decoded
// (pendingData), and that decode never leaves the function's own bounds.
func (d *Disassembler) noteData(start, end uint64) {
	if d == nil || end <= start {
		return
	}
	for _, r := range d.pendingData {
		if start >= r.Start && end <= r.End {
			return
		}
	}
	d.pendingData = append(d.pendingData, elfloader.AddrRange{Start: start, End: end})
}

// pendingDataEnd returns the end of the noted data range containing addr.
func (d *Disassembler) pendingDataEnd(addr uint64) (uint64, bool) {
	end, found := uint64(0), false
	for _, r := range d.pendingData {
		if addr >= r.Start && addr < r.End && r.End > end {
			end, found = r.End, true
		}
	}
	return end, found
}

// crossesPendingData reports whether [start, end) overlaps a noted data range.
func (d *Disassembler) crossesPendingData(start, end uint64) bool {
	return rangesOverlap(d.pendingData, start, end)
}

func rangesOverlap(rs []elfloader.AddrRange, start, end uint64) bool {
	for _, r := range rs {
		if start < r.End && r.Start < end {
			return true
		}
	}
	return false
}

func (d *Disassembler) flushData() {
	if d == nil || len(d.pendingData) == 0 {
		return
	}
	d.pendingData = d.pendingData[:0]
}

// ReachableFunc is a compact index entry for a discovered function.
type ReachableFunc struct {
	Addr  uint64
	Insts int
}

// WalkReachable disassembles each reachable function and invokes visit, then
// drops the IR unless visit retains it. Call targets discovered in the
// function are enqueued. Decode errors skip that entry.
func (d *Disassembler) WalkReachable(entryAddrs []uint64, visit func(fn *Function) error) error {
	queue := make([]uint64, 0, len(entryAddrs)*2)
	visited := make(map[uint64]bool, len(entryAddrs)*2)

	for _, addr := range entryAddrs {
		if !visited[addr] && d.inCode(addr) {
			queue = append(queue, addr)
			visited[addr] = true
		}
	}

	for head := 0; head < len(queue); head++ {
		curr := queue[head]

		fn, newCalls, err := d.disasmFunction(curr)
		if err != nil {
			continue
		}
		if visit != nil {
			if err := visit(fn); err != nil {
				return err
			}
		}

		for _, target := range newCalls {
			if !visited[target] && d.inCode(target) {
				visited[target] = true
				queue = append(queue, target)
			}
		}
	}
	d.flushData()
	return nil
}

// isTailCallTarget reports whether a direct branch out of a function lands on a function entry:
// every such target in code is queued as a function by WalkReachable (the decoders add it to
// their discovered calls), so it is lifted as one and entered by a tail call.
func (d *Disassembler) isTailCallTarget(addr uint64) bool {
	return d != nil && d.inCode(addr)
}

// seedableFunc reports whether a RIP-relative address is worth queuing as a
// new function: see codePointerEntry.
func (d *Disassembler) seedableFunc(addr uint64) bool {
	if d == nil || d.elf == nil || !d.inCode(addr) {
		return false
	}
	return codePointerEntry(d.elf, addr)
}

// Non-PIE executables can pass a callback as an absolute MOV immediate.
// Require a known function start or a return followed by alignment padding
// so ordinary integer constants do not seed arbitrary instruction interiors.
func (d *Disassembler) absoluteCallback(inst x86asm.Inst) uint64 {
	imm, ok := inst.Args[1].(x86asm.Imm)
	if !ok || imm < 16 || inst.DataSize < 32 || d.elf == nil {
		return 0
	}
	a := uint64(imm)
	if a&15 != 0 || !d.inCode(a) || a >= uint64(len(d.elf.MemoryImage)) {
		return 0
	}
	if d.elf.IsFuncEntry(a) {
		return a
	}
	if d.elf.InUnwindScope(a) && !d.elf.InUnwindGap(a) {
		return 0
	}
	img := d.elf.MemoryImage
	for offset := uint64(1); offset <= 16; offset++ {
		i := a - offset
		if img[i] != 0xc3 {
			continue
		}
		j := i + 1
		for j < a {
			pad, err := x86asm.Decode(img[j:a], 64)
			if err != nil || pad.Op != x86asm.NOP || pad.Len == 0 {
				break
			}
			j += uint64(pad.Len)
		}
		if j == a && looksLikeGapFuncStart(img, a) {
			return a
		}
	}
	return 0
}

// AnalyzeReachable traverses and discovers all functions reachable from the given entry addresses.
func (d *Disassembler) AnalyzeReachable(entryAddrs []uint64) error {
	return d.WalkReachable(entryAddrs, func(fn *Function) error {
		d.Functions[fn.EntryAddr] = fn
		return nil
	})
}

// DiscoverReachable returns a compact address index of reachable functions
// without retaining their IR. Flag liveness is skipped during the walk.
func (d *Disassembler) DiscoverReachable(entryAddrs []uint64, progress func(nFn, nInst int)) ([]ReachableFunc, error) {
	prev := d.SkipFlagLiveness
	d.SkipFlagLiveness = true
	defer func() { d.SkipFlagLiveness = prev }()

	out := make([]ReachableFunc, 0, 1024)
	nInst := 0
	err := d.WalkReachable(entryAddrs, func(fn *Function) error {
		n := 0
		for _, b := range fn.Blocks {
			n += len(b.Insts)
		}
		out = append(out, ReachableFunc{Addr: fn.EntryAddr, Insts: n})
		nInst += n
		if progress != nil {
			progress(len(out), nInst)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	slices.SortFunc(out, func(a, b ReachableFunc) int {
		if a.Addr < b.Addr {
			return -1
		}
		if a.Addr > b.Addr {
			return 1
		}
		return 0
	})
	return out, nil
}

// DisasmFunction disassembles a single function starting at entryAddr (exported for testing).
func (d *Disassembler) DisasmFunction(entryAddr uint64) (*Function, []uint64, error) {
	return d.disasmFunction(entryAddr)
}

// disasmFunction disassembles a single function starting at entryAddr.
//
// The jump tables found while decoding are data (noteData). A table found after the decoder
// has already run over its bytes (the linear sweep of a sized symbol always does; a
// fall-through into the table can) makes the function decode again with the table known, so
// no instruction is decoded from table bytes. Each retry adds a range that overlapped decoded
// instructions and is skipped from then on, so the loop ends.
func (d *Disassembler) disasmFunction(entryAddr uint64) (*Function, []uint64, error) {
	d.flushData()
	capHits, capDetails, privStops := d.CapHits, len(d.CapHitDetails), d.PrivilegedStops
	for {
		known := len(d.pendingData)
		fn, calls, err := d.disasmFunctionOnce(entryAddr)
		if err != nil || !decodedOverlaps(fn, d.pendingData[known:]) {
			if err == nil && len(d.pendingData) > 0 && len(calls) > 0 {
				filtered := calls[:0]
				for _, c := range calls {
					if !pendingRangeHas(d.pendingData, c) {
						filtered = append(filtered, c)
					}
				}
				calls = filtered
			}
			return fn, calls, err
		}
		// The diagnostics of a discarded decode are not counted.
		d.CapHits, d.CapHitDetails, d.PrivilegedStops = capHits, d.CapHitDetails[:capDetails], privStops
	}
}

// decodedOverlaps reports whether an instruction of fn overlaps one of rs.
func decodedOverlaps(fn *Function, rs []elfloader.AddrRange) bool {
	if len(rs) == 0 {
		return false
	}
	for _, b := range fn.Blocks {
		if !rangesOverlap(rs, b.StartAddr, b.EndAddr) {
			continue
		}
		for _, in := range b.Insts {
			if rangesOverlap(rs, in.Address, in.Address+uint64(in.Inst.Len)) {
				return true
			}
		}
	}
	return false
}

func (d *Disassembler) disasmFunctionOnce(entryAddr uint64) (*Function, []uint64, error) {
	var size uint64
	if d.elf != nil {
		// Only an STT_FUNC size bounds a function. A TLS symbol's value is an offset in
		// the module's TLS block, not a guest address; companion modules keep those
		// offsets unrelocated, so one can collide with the address of a function to
		// decode (libc.prx TLS symbol 0x1d0, size 8, cut an eboot function at 0x1d8).
		if sym, ok := d.elf.SymbolByAddr[entryAddr]; ok && sym.Type == elf.STT_FUNC && sym.Size > 0 {
			size = sym.Size
		}
	}
	if size > 0 {
		end := d.functionEnd(entryAddr, size)
		if end > entryAddr {
			return d.disasmLinearFunction(entryAddr, end-entryAddr)
		}
	}
	return d.disasmBranchFollowing(entryAddr)
}

// disasmLinearFunction linearly decodes instructions within [entryAddr, entryAddr+size)
// and partitions them into basic blocks based on control flow leaders and jump tables.
func (d *Disassembler) disasmLinearFunction(entryAddr uint64, size uint64) (*Function, []uint64, error) {
	symName := fmt.Sprintf("fn_%x", entryAddr)
	if sym, ok := d.elf.SymbolByAddr[entryAddr]; ok && sym.Name != "" {
		symName = sym.Name
	}

	estInstCount := int(size/4) + 4
	fn := &Function{
		Name:       symName,
		EntryAddr:  entryAddr,
		EndAddr:    entryAddr + size,
		Blocks:     make(map[uint64]*BasicBlock, 8),
		BlockOrder: make([]uint64, 0, 8),
		JumpTables: make(map[uint64][]uint64),
	}

	fnEnd := entryAddr + size
	insts := make([]Instruction, 0, estInstCount)
	discoveredCalls := make([]uint64, 0, 8)

	pc := entryAddr
	for pc < fnEnd {
		// A known jump table inside the function is skipped; decoding goes on after it.
		if end, ok := d.pendingDataEnd(pc); ok {
			pc = end
			continue
		}
		if !d.inCode(pc) {
			break
		}

		inst, err := Decode(d.elf.MemoryImage[pc:])
		if err != nil || inst.Len == 0 || d.crossesPendingData(pc, pc+uint64(inst.Len)) {
			// Do not truncate the rest of the function on an unexpected byte or decode failure.
			// Insert a 1-byte UD2 placeholder so execution traps if reached, and continue
			// decoding subsequent instructions so that leaders, subsequent blocks, and
			// function epilogues (e.g. pop rbp; ret) are preserved.
			wrapped := Instruction{
				Address: pc,
				Inst: x86asm.Inst{
					Op:  x86asm.UD2,
					Len: 1,
				},
			}
			insts = append(insts, wrapped)
			pc++
			continue
		}
		if inst.Op == 0 {
			inst.Op = x86asm.UD2
		}
		wrapped := Instruction{
			Address: pc,
			Inst:    inst,
		}
		insts = append(insts, wrapped)

		nextPC := pc + uint64(inst.Len)

		// Record calls
		if inst.Op == x86asm.CALL {
			if rel, ok := inst.Args[0].(x86asm.Rel); ok {
				target := uint64(int64(nextPC) + int64(rel))
				discoveredCalls = append(discoveredCalls, target)
			}
		}

		if inst.Op == x86asm.MOV {
			if a := d.absoluteCallback(inst); a != 0 {
				discoveredCalls = append(discoveredCalls, a)
			}
		}
		// Record function pointers loaded via LEA RIP+disp.
		// Jump tables also use LEA; only seed a call if the target looks like a prologue.
		if inst.Op == x86asm.LEA {
			if mem, ok := inst.Args[1].(x86asm.Mem); ok && mem.Base == x86asm.RIP {
				disp := int64(int32(mem.Disp))
				target := uint64(int64(nextPC) + disp)
				if (target < entryAddr || target >= fnEnd) && d.seedableFunc(target) {
					discoveredCalls = append(discoveredCalls, target)
				}
			}
		}

		pc = nextPC
	}

	if len(insts) == 0 {
		return nil, nil, fmt.Errorf("no instructions decoded for function at 0x%x", entryAddr)
	}

	// Relocation targets inside the function are leaders. The addends are pre-sorted, so the
	// function's own ones are one binary-searched range instead of a full relocation scan.
	var relocLeaders []uint64
	if lo, _ := slices.BinarySearch(d.relocAddends, entryAddr); lo < len(d.relocAddends) {
		if hi, _ := slices.BinarySearch(d.relocAddends, fnEnd); hi > lo {
			relocLeaders = d.relocAddends[lo:hi]
		}
	}

	// Exception landing pads are entered by the unwinder, not by a branch: each starts a block.
	pads := d.elf.LandingPadsIn(entryAddr, fnEnd)

	// A switch whose bounds check is in another block is proven through the block graph
	// (proveLinearTables). A newly proven table can change the leaders, and so the graph, so
	// the blocks are built again until no further table is proven.
	// The targets of a table whose length is not proven come from a scan that can overrun the
	// table; as in the branch-following decoder they are left out until the proofs are done.
	var proven map[uint64]ResolvedJumpTable
	leaders := make(map[uint64]bool, len(insts)/4+1)
	for {
		calls, withheld := d.linearBlocks(fn, insts, relocLeaders, pads, leaders, &proven, false)
		if !d.proveLinearTables(fn, &proven) {
			if withheld {
				calls, _ = d.linearBlocks(fn, insts, relocLeaders, pads, leaders, &proven, true)
			}
			discoveredCalls = append(discoveredCalls, calls...)
			break
		}
	}

	fn.UsesYmm = usesYmm(fn)
	d.analyzeBlockFlagLiveness(fn)
	if !d.SkipFlagLiveness {
		analyzeCarryOverflowLiveness(fn, d.isTailCallTarget)
	}
	return fn, discoveredCalls, nil
}

// linearBlocks partitions the linear decode of fn into basic blocks: it fills fn.Blocks,
// fn.BlockOrder and fn.JumpTables, and returns the transfers out of the function. A jmp in
// proven uses that table; any other indirect jmp is resolved from its own straight-line run,
// and a table proven there is added to proven (allocated on first use). The targets of a table
// that is not proven are used only with unproven set; withheld reports that some were left out.
// relocLeaders and pads (the function's exception landing pads) start blocks. leaders is
// scratch space.
func (d *Disassembler) linearBlocks(fn *Function, insts []Instruction, relocLeaders, pads []uint64, leaders map[uint64]bool,
	proven *map[uint64]ResolvedJumpTable, unproven bool) (calls []uint64, withheld bool) {
	entryAddr, fnEnd := fn.EntryAddr, fn.EndAddr
	clear(fn.Blocks)
	clear(fn.JumpTables)
	fn.BlockOrder = fn.BlockOrder[:0]

	clear(leaders)
	leaders[entryAddr] = true
	for _, t := range relocLeaders {
		leaders[t] = true
	}
	for _, t := range pads {
		leaders[t] = true
	}
	for i, inst := range insts {
		nextPC := inst.Address + uint64(inst.Inst.Len)
		// The instruction after skipped data starts a block: no block runs across the gap.
		if i+1 < len(insts) && insts[i+1].Address != nextPC {
			leaders[insts[i+1].Address] = true
		}

		switch {
		case inst.Inst.Op == x86asm.JMP:
			if rel, ok := inst.Inst.Args[0].(x86asm.Rel); ok {
				target := uint64(int64(nextPC) + int64(rel))
				if target >= entryAddr && target < fnEnd {
					leaders[target] = true
				} else {
					// Tail call to another function
					calls = append(calls, target)
				}
			} else {
				sw, ok := (*proven)[inst.Address]
				if !ok {
					sw, ok = d.ResolveJumpTable(insts[:i+1], func(reg x86asm.Reg) (uint64, bool) {
						addr, found, _ := traceLEA(insts, i, reg)
						return addr, found
					}, nil, entryAddr, fnEnd)
					if ok && sw.Count > 0 {
						if *proven == nil {
							*proven = make(map[uint64]ResolvedJumpTable)
						}
						(*proven)[inst.Address] = sw
					}
				}
				if ok && len(sw.Targets) > 0 && sw.Count <= 0 && !unproven {
					withheld = true
				} else if ok && len(sw.Targets) > 0 {
					// An indirect jmp through a jump table.
					fn.JumpTables[inst.Address] = sw.Targets
					for _, target := range sw.Targets {
						if target >= entryAddr && target < fnEnd {
							leaders[target] = true
						} else {
							calls = append(calls, target)
						}
					}
				}
			}
			if nextPC < fnEnd {
				leaders[nextPC] = true
			}

		case isJcc(inst.Inst.Op):
			if rel, ok := inst.Inst.Args[0].(x86asm.Rel); ok {
				target := uint64(int64(nextPC) + int64(rel))
				if target >= entryAddr && target < fnEnd {
					leaders[target] = true
				} else if d.inCode(target) {
					calls = append(calls, target)
				}
			}
			if nextPC < fnEnd {
				leaders[nextPC] = true
			}

		case inst.Inst.Op == x86asm.CALL:
			if d.isNoReturn(callTarget(inst)) && nextPC < fnEnd {
				leaders[nextPC] = true
			}

		case inst.Inst.Op == x86asm.RET || inst.Inst.Op == x86asm.UD2:
			if nextPC < fnEnd {
				leaders[nextPC] = true
			}
		}
	}

	// Build basic blocks. A block ends where its last instruction ends. A block's run is
	// contiguous in insts and instructions belong to exactly one block, so the block can view
	// its run instead of copying it; the three-index slice caps the capacity so an append
	// allocates instead of writing into the next block's tail.
	var cur *BasicBlock
	blockStart := 0
	flush := func(end int) {
		if cur == nil || end <= blockStart {
			return
		}
		cur.Insts = insts[blockStart:end:end]
		last := cur.Insts[len(cur.Insts)-1]
		cur.EndAddr = last.Address + uint64(last.Inst.Len)
		fn.Blocks[cur.StartAddr] = cur
	}
	for i, inst := range insts {
		if leaders[inst.Address] || cur == nil {
			flush(i)
			cur = &BasicBlock{StartAddr: inst.Address}
			blockStart = i
		}
	}
	flush(len(insts))

	for addr := range fn.Blocks {
		fn.BlockOrder = append(fn.BlockOrder, addr)
	}
	slices.Sort(fn.BlockOrder)
	return calls, withheld
}

// callTarget is the direct or RIP-relative indirect target of a call, 0 for any other.
func callTarget(inst Instruction) uint64 {
	next := inst.Address + uint64(inst.Inst.Len)
	if rel, ok := inst.Inst.Args[0].(x86asm.Rel); ok {
		return uint64(int64(next) + int64(rel))
	}
	if mem, ok := inst.Inst.Args[0].(x86asm.Mem); ok && mem.Base == x86asm.RIP {
		return uint64(int64(next) + int64(int32(mem.Disp)))
	}
	return 0
}

// proveLinearTables resolves each indirect jmp of the linear decode of fn whose table is not
// in proven again, with the searches for the table address, the bounds check and the index
// source in its predecessor blocks (blockGraph), as the branch-following decoder does. It
// reports whether a table was proven (added to proven).
func (d *Disassembler) proveLinearTables(fn *Function, proven *map[uint64]ResolvedJumpTable) bool {
	var g *blockGraph
	changed := false
	for _, start := range fn.BlockOrder {
		b := fn.Blocks[start]
		last := b.Insts[len(b.Insts)-1]
		if last.Inst.Op != x86asm.JMP {
			continue
		}
		if _, ok := last.Inst.Args[0].(x86asm.Rel); ok {
			continue
		}
		if _, ok := (*proven)[last.Address]; ok {
			continue
		}
		if g == nil {
			g = linearGraph(fn)
		}
		sw, ok := d.resolveJumpTableCapped(b.Insts,
			func(reg x86asm.Reg) (uint64, bool) { return g.tableAddr(start, reg) },
			func(idxReg x86asm.Reg) (int, bool) { return g.count(start, idxReg) },
			func(idxReg x86asm.Reg) int { return g.indexCap(start, idxReg) },
			0, fn.EntryAddr, fn.EndAddr)
		if ok && sw.Count > 0 {
			if *proven == nil {
				*proven = make(map[uint64]ResolvedJumpTable)
			}
			(*proven)[last.Address] = sw
			changed = true
		}
	}
	return changed
}

// linearGraph is the predecessor graph of the blocks of fn (blockSuccessors).
func linearGraph(fn *Function) *blockGraph {
	g := &blockGraph{
		preds: make(map[uint64][]uint64, len(fn.Blocks)),
		insts: make(map[uint64][]Instruction, len(fn.Blocks)),
	}
	for _, start := range fn.BlockOrder {
		b := fn.Blocks[start]
		g.insts[start] = b.Insts
		succs, _ := blockSuccessors(fn, b, nil)
		for _, t := range succs {
			g.preds[t] = append(g.preds[t], start)
		}
	}
	return g
}

// findJumpTableTargets reads a 32-bit PIC jump table at tableAddr. Entries are
// signed offsets from the table itself; recovery does not depend on section names
// (SELF/PRX images often have no section headers).
func (d *Disassembler) findJumpTableTargets(tableAddr uint64, fnStart, fnEnd uint64) []uint64 {
	return d.readPIC32Targets(tableAddr, tableAddr, 0, fnStart, fnEnd)
}

// disasmBranchFollowing disassembles a single function starting at entryAddr (fallback).
func (d *Disassembler) disasmBranchFollowing(entryAddr uint64) (*Function, []uint64, error) {
	symName := fmt.Sprintf("fn_%x", entryAddr)
	if sym, ok := d.elf.SymbolByAddr[entryAddr]; ok && sym.Name != "" {
		symName = sym.Name
	}

	fn := &Function{
		Name:       symName,
		EntryAddr:  entryAddr,
		Blocks:     make(map[uint64]*BasicBlock),
		JumpTables: make(map[uint64][]uint64),
	}

	var discoveredCalls []uint64
	blockQueue := []uint64{entryAddr}
	blockVisited := make(map[uint64]bool)
	blockVisited[entryAddr] = true

	// Also track instructions to detect block splits
	instAtAddr := make(map[uint64]Instruction)
	jumpTargets := make(map[uint64]bool)
	jumpTargets[entryAddr] = true

	blockPreds := make(map[uint64][]uint64)
	blockInsts := make(map[uint64][]Instruction)
	enqueueBlock := func(target uint64) {
		if target == 0 || !d.inCode(target) {
			return
		}
		jumpTargets[target] = true
		if !blockVisited[target] {
			blockVisited[target] = true
			blockQueue = append(blockQueue, target)
		}
	}

	// Without a symbol size or an unwind extent, functionEnd is the whole RX
	// range. The caps stop a fallthrough into data from becoming one
	// multi-megabyte function. Real compiler blocks are far smaller.
	const maxBlockBytes = 8192
	maxFnInsts := 32768
	if d.elf != nil && d.elf.InUnwindScope(entryAddr) {
		// Functions backed by unwind metadata have an explicit upper bound (fnEnd).
		// Allow larger instruction limits for monolithic engine dispatchers
		// (NHL 24's fn_28c8700 spans about 1 MB of code).
		maxFnInsts = 1 << 20
	}
	fnEnd := d.functionEnd(entryAddr, 0)
	inside := func(addr uint64) bool {
		return addr >= entryAddr && addr < fnEnd && d.inCode(addr)
	}
	// Exception landing pads are entered by the unwinder, not by a branch: they are roots.
	for _, pad := range d.elf.LandingPadsIn(entryAddr, fnEnd) {
		if inside(pad) {
			enqueueBlock(pad)
		}
	}
	var blockStart uint64
	// A direct transfer past the function is a tail call, not another block.
	edge := func(target uint64) {
		blockPreds[target] = append(blockPreds[target], blockStart)
		if inside(target) {
			enqueueBlock(target)
			return
		}
		if target != 0 && d.inCode(target) {
			discoveredCalls = append(discoveredCalls, target)
		}
	}

	capped := false
	var capReason string
	var capPC uint64
	// Switch tables whose length could not be proven are scanned until the
	// entries stop looking like code addresses, which can overrun into the
	// next table and yield targets in the middle of real instructions. Their
	// targets are added only after all other code is decoded, and the scan is
	// cut at the first entry that lands inside an already decoded instruction.
	type weakSwitch struct {
		pc, from uint64
		targets  []uint64
	}
	var weak []weakSwitch
	insideDecoded := func(target uint64) bool {
		for back := uint64(1); back < 16 && back <= target; back++ {
			if in, ok := instAtAddr[target-back]; ok && uint64(in.Inst.Len) > back {
				return true
			}
		}
		return false
	}
	head := 0
	for {
		for ; head < len(blockQueue); head++ {
			if len(instAtAddr) >= maxFnInsts {
				capped = true
				capReason = fmt.Sprintf("function instruction count (%d) >= cap (%d)", len(instAtAddr), maxFnInsts)
				capPC = blockQueue[head]
				break
			}
			blockStart = blockQueue[head]
			pc := blockStart
			var curBlock []Instruction

			for pc < fnEnd && d.inCode(pc) {
				if pc >= uint64(len(d.elf.MemoryImage)) {
					break
				}

				inst, err := Decode(d.elf.MemoryImage[pc:])
				if err != nil || inst.Len == 0 || d.crossesPendingData(pc, pc+uint64(inst.Len)) {
					break
				}
				if inst.Op == 0 {
					inst.Op = x86asm.UD2
				}
				if isPrivileged(inst.Op) {
					d.PrivilegedStops++
					break
				}

				wrapped := Instruction{
					Address: pc,
					Inst:    inst,
				}
				instAtAddr[pc] = wrapped
				curBlock = append(curBlock, wrapped)

				nextPC := pc + uint64(inst.Len)

				isBranch := false
				isTerminal := false

				switch inst.Op {
				case x86asm.JMP:
					isBranch = true
					isTerminal = true
					if rel, ok := inst.Args[0].(x86asm.Rel); ok {
						edge(uint64(int64(nextPC) + int64(rel)))
					} else {
						g := blockGraph{preds: blockPreds, insts: blockInsts}
						jmpBlock := blockStart
						findTableAddr := func(reg x86asm.Reg) (uint64, bool) { return g.tableAddr(jmpBlock, reg) }
						findCount := func(idxReg x86asm.Reg) (int, bool) { return g.count(jmpBlock, idxReg) }
						findCap := func(idxReg x86asm.Reg) int { return g.indexCap(jmpBlock, idxReg) }

						// curBlock is the decode run that ends at the jmp: straight-line code, so
						// a real execution path to it (another path may join inside it), and
						// the backward searches cover all of it.
						if sw, ok := d.resolveJumpTableCapped(curBlock, findTableAddr, findCount, findCap, 0, entryAddr, fnEnd); ok && len(sw.Targets) > 0 && sw.Count <= 0 {
							weak = append(weak, weakSwitch{pc: pc, from: blockStart, targets: sw.Targets})
						} else if ok && len(sw.Targets) > 0 {
							fn.JumpTables[pc] = sw.Targets
							for _, target := range sw.Targets {
								edge(target)
							}
						}
					}
				case x86asm.RET:
					isTerminal = true
				case x86asm.UD2:
					isTerminal = true
				case x86asm.CALL:
					// Call does not terminate the basic block unless target is noreturn.
					if rel, ok := inst.Args[0].(x86asm.Rel); ok {
						target := uint64(int64(nextPC) + int64(rel))
						discoveredCalls = append(discoveredCalls, target)
						if d.isNoReturn(target) {
							isTerminal = true
						}
					} else if mem, ok := inst.Args[0].(x86asm.Mem); ok && mem.Base == x86asm.RIP {
						disp := int64(int32(mem.Disp))
						target := uint64(int64(nextPC) + disp)
						if d.isNoReturn(target) {
							isTerminal = true
						}
					}
				case x86asm.MOV:
					if a := d.absoluteCallback(inst); a != 0 {
						discoveredCalls = append(discoveredCalls, a)
					}
				case x86asm.LEA:
					if mem, ok := inst.Args[1].(x86asm.Mem); ok && mem.Base == x86asm.RIP {
						disp := int64(int32(mem.Disp))
						target := uint64(int64(nextPC) + disp)
						if d.seedableFunc(target) {
							discoveredCalls = append(discoveredCalls, target)
						}
					}
				default:
					if isJcc(inst.Op) {
						isBranch = true
						if rel, ok := inst.Args[0].(x86asm.Rel); ok {
							edge(uint64(int64(nextPC) + int64(rel)))
						}
						if inside(nextPC) {
							edge(nextPC)
						}
					}
				}

				pc = nextPC
				if isTerminal || isBranch {
					break
				}
				if pc-blockStart >= maxBlockBytes {
					// Block splitting: do not truncate function or drop code.
					// Split the oversized block by enqueuing a fallthrough edge
					// to the next PC and terminate the current block.
					if inside(pc) {
						edge(pc)
					}
					break
				}
				if len(instAtAddr) >= maxFnInsts {
					capped = true
					capReason = fmt.Sprintf("function instruction count (%d) >= cap (%d)", len(instAtAddr), maxFnInsts)
					capPC = pc
					break
				}
			}
			blockInsts[blockStart] = curBlock
		}
		if capped || len(weak) == 0 {
			break
		}
		pending := weak
		weak = nil
		for _, w := range pending {
			var accepted []uint64
			for _, t := range w.targets {
				if _, ok := instAtAddr[t]; !ok && insideDecoded(t) {
					break
				}
				accepted = append(accepted, t)
			}
			if len(accepted) == 0 {
				continue
			}
			fn.JumpTables[w.pc] = accepted
			blockStart = w.from
			for _, t := range accepted {
				edge(t)
			}
		}
	}
	if capped {
		d.CapHits++
		d.CapHitDetails = append(d.CapHitDetails, CapHitInfo{
			EntryAddr: entryAddr,
			Name:      symName,
			Reason:    capReason,
			PC:        capPC,
			InstCount: len(instAtAddr),
		})
	}

	if len(instAtAddr) == 0 {
		return nil, nil, fmt.Errorf("no instructions decoded for function at 0x%x", entryAddr)
	}

	// Identify basic block leaders
	leaders := make(map[uint64]bool)
	leaders[entryAddr] = true
	for target := range jumpTargets {
		if _, ok := instAtAddr[target]; ok {
			leaders[target] = true
		}
	}

	// Sort instruction addresses
	sortedAddrs := make([]uint64, 0, len(instAtAddr))
	for addr := range instAtAddr {
		sortedAddrs = append(sortedAddrs, addr)
	}
	slices.Sort(sortedAddrs)

	// A branch into the middle of an instruction gives two overlapping instruction streams, and
	// in address order an instruction of one stream can sit between an instruction of the other
	// and its successor. Blocks must not run on across such a seam: the instruction after the
	// seam starts a block, and so does the address the instruction before it falls through to.
	for i := 0; i+1 < len(sortedAddrs); i++ {
		in := instAtAddr[sortedAddrs[i]]
		end := in.Address + uint64(in.Inst.Len)
		if sortedAddrs[i+1] == end {
			continue
		}
		leaders[sortedAddrs[i+1]] = true
		if _, ok := instAtAddr[end]; ok {
			leaders[end] = true
		}
	}

	// Build basic blocks. A block ends where its last instruction ends (the fall-through
	// address), which is not always where the next block in address order starts.
	var currentBlock *BasicBlock
	for _, addr := range sortedAddrs {
		inst := instAtAddr[addr]
		if leaders[addr] || currentBlock == nil {
			if currentBlock != nil && len(currentBlock.Insts) > 0 {
				lastInst := currentBlock.Insts[len(currentBlock.Insts)-1]
				currentBlock.EndAddr = lastInst.Address + uint64(lastInst.Inst.Len)
				fn.Blocks[currentBlock.StartAddr] = currentBlock
			}
			currentBlock = &BasicBlock{
				StartAddr: addr,
				Insts:     []Instruction{inst},
			}
		} else {
			currentBlock.Insts = append(currentBlock.Insts, inst)
		}
	}
	if currentBlock != nil && len(currentBlock.Insts) > 0 {
		lastInst := currentBlock.Insts[len(currentBlock.Insts)-1]
		currentBlock.EndAddr = lastInst.Address + uint64(lastInst.Inst.Len)
		fn.Blocks[currentBlock.StartAddr] = currentBlock
	}

	// Sort block addresses
	for addr := range fn.Blocks {
		fn.BlockOrder = append(fn.BlockOrder, addr)
	}
	slices.Sort(fn.BlockOrder)

	maxEnd := entryAddr
	for _, b := range fn.Blocks {
		if b.EndAddr > maxEnd {
			maxEnd = b.EndAddr
		}
	}
	fn.EndAddr = maxEnd

	fn.UsesYmm = usesYmm(fn)
	d.analyzeBlockFlagLiveness(fn)
	if !d.SkipFlagLiveness {
		analyzeCarryOverflowLiveness(fn, d.isTailCallTarget)
	}
	return fn, discoveredCalls, nil
}

func (d *Disassembler) analyzeBlockFlagLiveness(fn *Function) {
	if d == nil || d.SkipFlagLiveness || fn == nil {
		return
	}
	for _, block := range fn.Blocks {
		flagsLive := true // Conservatively assume flags are live at block boundary
		for i := len(block.Insts) - 1; i >= 0; i-- {
			inst := &block.Insts[i]
			reads := readsAnyFlag(inst.Inst)
			definesAll := definesAllFlags(inst.Inst)

			if definesAll {
				if !flagsLive {
					inst.SkipFlags = true
				}
				flagsLive = false
			}

			if reads {
				flagsLive = true
			}
		}
	}
}

// definesAllFlags reports instructions that write (or leave undefined) every arithmetic flag, so
// earlier flag values cannot be observed after them. A shift or rotate by CL or by a masked
// count of 0 leaves the flags unchanged and does not count.
func definesAllFlags(inst x86asm.Inst) bool {
	switch inst.Op {
	case x86asm.ADD, x86asm.SUB, x86asm.CMP, x86asm.TEST,
		x86asm.AND, x86asm.OR, x86asm.XOR, x86asm.NEG,
		x86asm.TZCNT, x86asm.LZCNT, x86asm.BSF, x86asm.BSR:
		return true
	case x86asm.SHL, x86asm.SHR, x86asm.SAR:
		c, ok := shiftImmCount(inst)
		return ok && c != 0
	default:
		return false
	}
}

func isSetcc(op x86asm.Op) bool {
	switch op {
	case x86asm.SETA, x86asm.SETAE, x86asm.SETB, x86asm.SETBE,
		x86asm.SETE, x86asm.SETG, x86asm.SETGE, x86asm.SETL,
		x86asm.SETLE, x86asm.SETNE, x86asm.SETNO, x86asm.SETNP,
		x86asm.SETNS, x86asm.SETO, x86asm.SETP, x86asm.SETS:
		return true
	default:
		return false
	}
}

func isCmovcc(op x86asm.Op) bool {
	switch op {
	case x86asm.CMOVA, x86asm.CMOVAE, x86asm.CMOVB, x86asm.CMOVBE,
		x86asm.CMOVE, x86asm.CMOVG, x86asm.CMOVGE, x86asm.CMOVL,
		x86asm.CMOVLE, x86asm.CMOVNE, x86asm.CMOVNO, x86asm.CMOVNP,
		x86asm.CMOVNS, x86asm.CMOVO, x86asm.CMOVP, x86asm.CMOVS:
		return true
	default:
		return false
	}
}

// isPrivileged reports opcodes that do not appear in Jaguar user-mode code.
// Decoding one means the PC is not an instruction boundary.
func isPrivileged(op x86asm.Op) bool {
	switch op {
	case x86asm.IN, x86asm.INSB, x86asm.INSW, x86asm.INSD,
		x86asm.OUT, x86asm.OUTSB, x86asm.OUTSW, x86asm.OUTSD,
		x86asm.CLI, x86asm.STI, x86asm.HLT,
		x86asm.IRET, x86asm.IRETD, x86asm.IRETQ,
		x86asm.LGDT, x86asm.CLTS, x86asm.WBINVD, x86asm.INVD, x86asm.INVLPG,
		x86asm.RDMSR, x86asm.WRMSR, x86asm.SWAPGS, x86asm.SYSRET, x86asm.SYSEXIT:
		return true
	default:
		return false
	}
}

// isJcc reports the conditional branches: Jcc, JrCXZ and LOOP/LOOPE/LOOPNE.
func isJcc(op x86asm.Op) bool {
	switch op {
	case x86asm.JA, x86asm.JAE, x86asm.JB, x86asm.JBE,
		x86asm.JCXZ, x86asm.JECXZ, x86asm.JRCXZ, x86asm.LOOP, x86asm.LOOPE, x86asm.LOOPNE,
		x86asm.JE, x86asm.JG, x86asm.JGE,
		x86asm.JL, x86asm.JLE, x86asm.JNE,
		x86asm.JNO, x86asm.JNP, x86asm.JNS,
		x86asm.JO, x86asm.JP, x86asm.JS:
		return true
	default:
		return false
	}
}

// usesYmm reports whether an instruction of fn names a YMM register.
func usesYmm(fn *Function) bool {
	for _, b := range fn.Blocks {
		for _, in := range b.Insts {
			for _, a := range in.Inst.Args {
				if a == nil {
					break
				}
				if r, ok := a.(x86asm.Reg); ok && r >= x86asm.Y0 && r <= x86asm.Y15 {
					return true
				}
			}
		}
	}
	return false
}
