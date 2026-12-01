# GCN Recompiler Custom Patches and Upstream Divergence

This document catalogs all custom extensions, architecture adaptations, and bugfixes in `3rdparty/gcn-recompiler` relative to upstream `shadPS4`.

Any future changes, opcode implementations, or pass modifications in `3rdparty/gcn-recompiler` **MUST** be recorded in this document.

---

## 1. Architectural Adaptations for macOS / Apple Silicon (ARM64 & Metal)

### 1.1 Portable Bytecode SRT Walker (`RunSrtProgram`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/srt.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/flatten_extended_userdata_pass.cpp`
- **Rationale**: Upstream `shadPS4` implements the Shader Resource Table (SRT) walker using an x86-64 JIT engine (`Xbyak`) and OS signal handling (`SIGSEGV` patching). On ARM64 macOS, JIT pages with signal faulting are both non-portable and incompatible with Apple Silicon W^X / codesigning constraints.
- **Implementation**: Replaced with a lightweight, sandboxed bytecode virtual machine (`Shader::RunSrtProgram`) and instruction set (`SrtOp`) that interprets table walking, bounds checking, and pointer chasing deterministically on the host CPU.

### 1.2 Wave64 Emulation on SIMD32 Hardware
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/lower_wave64_pass.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/predicate_wave64_pass.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/wave_uniformity.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/lane_mask_bits.h`
- **Rationale**: AMD GCN natively executes in 64-thread wavefronts (Wave64). Apple Silicon GPUs natively execute SIMD32 threadgroups.
- **Implementation**: `LowerWave64` and `PredicateWave64` split 64-bit execution masks and ballots into low and high 32-bit halves, allowing wave64 shaders to execute correctly across Metal SIMD32 lanes.

### 1.3 Metal 1D Image to 2D Texture Lowering (`Is1DAs2D`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/video_core/amdgpu/resource.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_image.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp`
- **Rationale**: Metal does not support 1D textures with block-compressed formats or mipmaps.
- **Implementation**: All 1D images are translated into 2D textures with height 1. Coordinates `x` are mapped to `(x, 0)` for loads and `(u, 0.5)` for sampling.

### 1.4 C-ABI Host Interface and MSL Pipeline
- **Files**:
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h`
  - `3rdparty/gcn-recompiler/src/api/gcn_recompiler.cpp`
  - `3rdparty/gcn-recompiler/src/api/gcn_msl.cpp`
  - `3rdparty/gcn-recompiler/src/api/gcn_shader_cache.cpp`
- **Rationale**: PS4Recomp operates with a clean C interface between the Go runtime / Objective-C GNM Metal driver and the C++ recompiler.
- **Implementation**: Provides shader translation to SPIR-V, conversion to Metal Shading Language (MSL) via `spirv-cross`, reflection of descriptor bindings, and pipeline caching.

---

## 2. Resource Lowering & Dynamic Binding Patches

### 2.1 Dynamic Image Table Lowering (`LowerDynamicImageTable`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/info.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp`
- **Rationale**: In PS4 games (e.g. Uncharted 4, God of War), pixel and vertex shaders dynamically index texture descriptor arrays ($T\#$) at runtime using values known only during draw execution.
- **Supported Bounds**:
  1. `ImageTableKind::Records`: Table bounded by buffer size.
  2. `ImageTableKind::Indexed`: Table bounded by distinct indices scanned from index buffers (`SrtOp::CollectIndices`).
  3. `ImageTableKind::Loop`: Table bounded by loop counter iteration limits (`MatchLoopCounter`).
  4. `ImageTableKind::BitScan`: Table bounded by least-significant-bit indices from `FindILsb32` / `v_ffbl_b32` with immediate or runtime bitmasks (`MatchBitScanBound`).
  5. `ImageTableKind::ScalarIndex`: one entry for `ReadLane` / `ReadFirstLane(ConvertU32F32(BitCastF32U32(ReadConstBuffer(...))))` when the source load's four-dword V# is contiguous in flattened user data or can be recovered from an already-patched buffer binding. The SRT copies the source float (respecting the buffer's immediate size), converts it with GCN's unsigned float-to-integer semantics, and copies that T# entry. The lane selector is not used as the table index.
  6. `ImageTableKind::Indexed` for a dynamic scalar-load offset of the form `((index * power_of_two_byte_stride + dword_aligned_byte_base) >> 2) + field`. `CollectBoundedFloatIndices` scans every in-bounds source dword in the reachable stride residue, applies GCN float-to-unsigned conversion, and keeps only entries overlapping the bounded T# buffer. It always includes index 0 for out-of-bounds scalar loads. More than 64 distinct reachable entries keeps the null-image fallback; no entries are truncated.
  7. `ImageTableKind::Indexed` for a wave-selected bitcast of the first component of a formatted 32-bit buffer load. The load must use an aligned power-of-two stride, a constant aligned offset, no buffer swizzle or vector offset, and a bit-preserving 32-bit float or integer format. The shader must not have writable buffers or dynamic guest-memory accesses. `CollectBoundedIndices` scans the complete reachable stride residue, including addresses reached after 32-bit wraparound, and includes zero for out-of-bounds loads. The existing 4,096-record and 64-entry limits apply without truncation; the renderer tracks scanned guest ranges for GPU-write hazards.
- **Table identity**: indexed tables include the flattened float-scan result in their key. A float-converting scan and a raw integer scan of the same buffer and offsets can produce different index sets and must not reuse one another's descriptor bindings.
- **Capacity-compatible reuse**: after exact permutation lookup fails, the renderer may reuse a compiled permutation whose lowered tables have enough slots for the draw's current bounds. The candidate's own SRT program is evaluated, unsupported tables still require their original bound buckets, and all image, buffer and sampler specializations are checked, including padding slots. Exact specialization equality and its cache hash remain unchanged; consequently this conservative fallback may miss reusable cached permutations but cannot bypass resource-format checks.

### 2.2 Unflattened Buffer Lowering to Guest Memory (`LowerDynamicBufferAccess`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp`
- **Rationale**: Dynamic buffer reads ($V\#$) that cannot be flattened through the SRT are transformed into direct guest memory accesses (`LoadGuestU32`), avoiding compilation failure.

### 2.3 Bitwise Unwrapping on T# Descriptors
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_discover_pass.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp`
- **Rationale**: Games like God of War mask or shift descriptor dwords in shader arithmetic (e.g. `BitwiseAnd32`, `ShiftRightLogical32`).
- **Implementation**: Unwrapped in `MarkReadConstBufferSharpSources` and `PatchImageSharp` to locate underlying constant buffer sources rather than aborting compilation.

---

## 3. Frontend & Opcode Additions

### 3.1 `DS_ORDERED_COUNT` (Opcode 1681)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/data_share.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.h`
- **Rationale**: Compute shaders in God of War utilize `DS_ORDERED_COUNT` for work-group wave ordering.
- **Implementation**: Translated via `ir.SharedAtomicIAdd` targeting the LDS ordered count counter.

### 3.2 64-bit Scalar Shift Instructions (`S_LSHR_B64`, `S_LSHL_B64`, `S_ASHR_I64`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/scalar_alu.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.h`
- **Rationale**: GCN ISA takes shift amounts for 64-bit shifts from a 32-bit scalar source operand (low 6 bits).
- **Implementation**: Added missing opcode `S_LSHR_B64`; corrected `S_LSHL_B64` and `S_ASHR_I64` to read 32-bit `src1` with `ir.BitwiseAnd(src1, ir.Imm32(0x3F))` instead of 64-bit register reads.

### 3.3 Flow Control & Hardware Registration (`S_GETREG_B32`, `S_SLEEP`, `EmitCut`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/scalar_flow.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.h`
- **Rationale**: Titles querying Liverpool hardware register state or geometry shader stream cuts.
- **Implementation**: Added `S_GETREG_B32` (returns virtual shader engine ID 0), ignored `S_SLEEP` with warning, and supported `SendMsgSimm::GsOp::EmitCut`.

### 3.4 Deferred Fragment Discard (`valid_mask_exported`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/export.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/scalar_flow.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.h`
- **Rationale**: When an export specifies `vm` (valid mask), GCN does not terminate fragment execution midway; instructions following the export still execute before inactive lanes are discarded.
- **Implementation**: Set `valid_mask_exported = true` during `EmitExport` and deferred `ir.Discard(ir.LogicalNot(ir.GetExec()))` to `S_ENDPGM`.

### 3.5 Alpha-to-Coverage / Alpha-to-Mask & MSAA Mask Emulation
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/export.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/runtime_info.h`
  - `3rdparty/gcn-recompiler/src/api/gcn_shader_cache.cpp`
- **Rationale**: Accurate multisample alpha-to-mask and pixel AA coverage mask emulation.
- **Implementation**: Synchronized `AlphaToMaskLevel`, `ExportAlphaToMask`, and `ReplicateSampleMask`; handled `aa_mask_per_pixel` in fragment setup; updated `HwFragmentRuntimeInfo` and bumped cache serialization version to 12 (`GCN_SHADER_CACHE_FORMAT "4"`).

### 3.6 Vector Memory Coherence Barriers (`BUFFER_WBINVL1`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/vector_memory.cpp`
- **Rationale**: Cache writeback and invalidation instructions in compute shaders.
- **Implementation**: Mapped `Opcode::BUFFER_WBINVL1` and `Opcode::BUFFER_WBINVL1_SC` to `ir.DeviceMemoryBarrier()`.

### 3.7 Preserved Custom Features (Do NOT overwrite during upstream sync)
- **Files**:
  - `frontend/translate/vector_alu.cpp`: Neo 16-bit ALU (`V_INT16_ARITH`, `V_CMP_16`), dynamic VGPR indexers `VMovRelSHelper` / `VMovRelDHelper`, and `ClampInf`/`SignBits` bitwise protections against Metal `-ffast-math`.
  - `frontend/translate/data_share.cpp`: `ir.ReadFirstLane(value, ir.GetExec())` for Wave64 on Metal SIMD32, `Optimization::SetLaneSourceVgpr` tracking.
  - `frontend/translate/scalar_alu.cpp`: Metal-safe 64-bit bit scanning in `S_FF1_I32_B64` using `ir.FindILsb(src0)` (host SIMD32 ballots only scan 32 bits).
  - `frontend/translate/vector_memory.cpp`: `BufferAddress` (with `addr64`), `ImageAddressBody` (PS4 Pro `a16` packed coordinates), and packed `d16` texel exports.
  - `frontend/translate/translate.cpp`: SDWA source/destination selects and `Lane64()` wavefront indexing for `ExecLo`/`ExecHi`.

---

## 4. IR Passes & Optimization Sync (Stage 2)

### 4.1 Dominator Calculation Stale State Reset
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/dominance.cpp`
- **Rationale**: When `ComputeDominators` runs multiple times or across mutating passes, stale dominator references can corrupt the dominance tree.
- **Implementation**: Added initialization loop resetting `block->immediate_dominator = nullptr` across all blocks before computing frontiers.

### 4.2 Deterministic Phi Simplification & GetUserData Disallow
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/phi_simplification_pass.cpp`
- **Rationale**: `GetUserData` (pointers to flattened SRT descriptors) must never be folded across basic block phis. Worklist iteration on `std::unordered_map` created non-deterministic shader compilation.
- **Implementation**: Added `IR::Opcode::GetUserData` to `IsDisallowedOp`; switched worklist loop to iterate ordered `sccs` vector.

### 4.3 Dead Phi Invalidation in LowerPhisToRegs
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/lower_phis_to_regs_pass.cpp`
- **Rationale**: Eliminates dead virtual registers from unreferenced phis before allocation.
- **Implementation**: Added `if (!inst.HasUses()) { inst.Invalidate(); continue; }`, while strictly preserving our `program.lane_mask_phis` scalar mask tracking for Wave64.

### 4.4 Non-Divergent Workgroup Dimension Filtering in LDS Barriers
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/shared_memory_barrier_pass.cpp`
- **Rationale**: Conditionals depending on `LocalInvocationId` along axes where `workgroup_size[axis] == 1` are identical across all invocations in the workgroup and therefore not divergent.
- **Implementation**: Filtered `workgroup_size[component] > 1` in `IsDivergent`, while strictly retaining our `BarrierPointBefore`, `IsPredicatedEnd`, and `lock_step` barrier insertions for Wave64 on Metal.

### 4.5 Robust Masked Bit Count Dynamic Matching in GDS Append/Consume
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp`
- **Rationale**: Compilers may emit `v_mbcnt_lo` and `v_mbcnt_hi` in either order.
- **Implementation**: Updated `IsMbcntWithExec` to return `std::pair<IR::Value, bool>`, dynamically asserting `is_hi_1 != is_hi_2` rather than expecting a hardcoded sequence.

### 4.6 Vector Undefined Opcode (`UndefF32x2`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/opcodes.inc`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/ssa_rewrite_pass.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_instructions.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_undefined.cpp`
- **Rationale**: SSA rewriting for 2-element float registers (`F32x2`).
- **Implementation**: Added `UndefF32x2` opcode and corresponding SPIR-V emitter returning `ctx.OpUndef(ctx.F32[2])`.

---

## 5. SPIR-V Backend Synchronization (Stage 3)

### 5.1 Multi-Write Cumulative SampleMask Combination
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_context_get_set.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_special.cpp`
- **Rationale**: Shaders with both Alpha-to-Mask/Coverage and MRTZ depth/stencil sample masks write to `SampleMask` in multiple passes; subsequent writes must be bitwise-ANDed rather than overwriting each other.
- **Implementation**: Initialized `sample_mask` output to `0xFFFFFFFF` in `EmitPrologue` if `stores.Get(SampleMask)`, and in `EmitSetAttribute` combined writes via `ctx.OpBitwiseAnd(current, value)`.

### 5.2 64-bit Floating-Point Bitcast (`BitCastF64U64`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_instructions.h`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_bitwise_conversion.cpp`
- **Rationale**: Emits `OpBitcast` for 64-bit integer to double float conversions.
- **Implementation**: Added `EmitBitCastF64U64`.

### 5.3 64-bit LSB Search (`EmitFindILsb64`)
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/emit_spirv_integer.cpp`
- **Rationale**: Normalized selection of the 32-bit offset high-word result.
- **Implementation**: Adjusted `EmitFindILsb64` to cleanly select `high_result` when the low word has no set bits.

### 5.4 Preserved Metal / macOS Safety Features
- **Files**:
  - `spirv_emit_context.h` / `spirv_emit_context.cpp`: Bounds checking (`EmitBoundsCheckedStore`, `EmitBoundsCheckedValue`) protecting against GPU crashes on out-of-range buffer accesses without Vulkan `robustBufferAccess`.
  - `spirv_emit_context.h` / `spirv_emit_context.cpp`: Buffer base misalignment compensation (`misalign`).
  - `emit_spirv_floating_point.cpp`: Integer bitcast IEEE-754 NaN and Inf protections (`EmitFPSaturate32`, `EmitFPIsNan32`, `EmitFPIsInf32`) immune to Metal `-ffast-math` optimization.
  - `spirv_emit_context.h` / `emit_spirv_context_get_set.cpp`: Dynamic guest memory access functions (`EmitLoadGuestU32`, `EmitStoreGuestU32`, `EmitGuestReportStatus`) and probe guarding.

---

## 6. Metal Hardware Constraint Workarounds

### 6.1 Color1DArray with >2048 Layers Lowered to 2D Texture
- **Files**:
  - `3rdparty/gcn-recompiler/src/video_core/amdgpu/resource.h` (`Is1DArrayAs2D`, `GetViewType`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/resource.h` (`IsCreatableImage`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`AddressType`, `get_coord`)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_resources.mm` (`DecodeImageUncached`, `GetTextureImpl`)
- **Rationale**: Apple Silicon Metal strictly limits `MTLTextureType2DArray` `arrayLength` to 2048. Titles like God of War (2018) allocate a 4096-layer material LUT texture of type `Color1DArray` (256x1x1, 4096 layers, 1 level). When treated as a 2D array, Metal aborts with `arrayLength (4096) is greater than max allowed size (2048)`, which previously caused PS4Recomp to reject it and bind it as a dummy null texture (causing missing material/lighting parameters).
- **Implementation**:
  - `Is1DArrayAs2D()` detects `Color1DArray` with `depth >= 2048`.
  - In `resource.h`, `IsCreatableImage` accepts `Color1DArray` with up to 16384 layers.
  - `GetViewType` and `AddressType` return `ImageType::Color2D` for such textures, emitting `texture2d<float>` instead of `texture2d_array<float>`.
  - In `resource_patching_pass.cpp`, sampling coordinate generation normalizes the slice index along dimension 1: `(slice + 0.5f) / float(height)`. For `ImageRead`, `(x, slice)` integer texel indexing is used directly.
  - In `ps4_gnm_resources.mm`, `DecodeImageUncached` and `GetTextureImpl` create `MTLTextureType2D` with `width = 256` and `height = 4096`, setting `num_layers = 1` and `layout_layers = 1` so surface layout does not overflow 32-bit total_size, and detiled memory rows are uploaded directly into Metal's 2D texture.

### 6.2 Dynamic Image Table Bitwise Mask Unwrapping
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`MatchTableSite`)
- **Rationale**: Shaders in titles like God of War (2018) load T# texture descriptors dynamically from constant buffer tables (`s_buffer_load_dwordx8`), and apply bitwise masks or shifts to dword 1 (e.g. `BitwiseAnd32`) to adjust descriptor fields at runtime. `MatchTableSite` previously expected every dword of `tsharp` to be directly `ReadConstBuffer`, which caused table recognition to fail. The recompiler consequently dropped the table binding and fell back to patching the image instruction to read the dummy null image (25 shaders reading black textures).
- **Implementation**:
  - In `MatchTableSite`, unwrapped `BitwiseAnd32`, `BitwiseOr32`, `ShiftLeftLogical32`, and `ShiftRightLogical32` instructions recursively down to the underlying `ReadConstBuffer`, allowing dynamic T# descriptor tables with masked dwords to be matched and lowered properly.

### 6.3 Static Sharp Descriptor Bitwise Unwrapping
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`SharpLocationFromSource`, `IsFlattenedSharpDword`)
- **Rationale**: In complex shaders (e.g. God of War materials), static T# image descriptors passed via user data or constant buffers may also have bitwise mask or shift operations applied to individual dwords (such as dword 1 for LOD/format flags). `SharpLocationFromSource` and `IsFlattenedSharpDword` previously only inspected the root instruction opcode (`GetUserData`, `ReadConst`, `ReadConstBuffer`), rejecting masked dwords as `UNKNOWN_LOCATION` / non-flattened and causing `ConstructSharpFetch` to treat the fetch as `Invalid`, falling back to reading the null image.
- **Implementation**:
  - Unwrapped bitwise instructions (`BitwiseAnd32`, `BitwiseOr32`, `ShiftLeftLogical32`, `ShiftRightLogical32`) in both `SharpLocationFromSource` and `IsFlattenedSharpDword` down to the root constant or user-data instruction, preserving the flatbuf location so static descriptor fetches resolve correctly.




### 6.4 LS / ES Kernels Without Compute Stage-In
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/frontend/translate/translate.cpp` (`Translator::EmitFetch`)
  - `3rdparty/gcn-recompiler/src/api/gcn_msl.cpp` (`TakeStageInRegionFromBuffer`, `ConvertOnce`)
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` (`GCN_TESS_STAGE_IN_REGION_SLOT`)
  - `3rdparty/gcn-recompiler/tests/tess_gs_smoke.mm` (`CheckTessVertexKernel`)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_draw.mm` (`EncodeTessDraw`, `EncodeGsDraw`, `GetTessPipelines`, `GetGsPipelines`)
- **Rationale**: The LS (tessellation) and ES (geometry) stages run as compute kernels, translated by SPIRV-Cross in `vertex_for_tessellation` mode. Those kernels read their vertex range from the compute stage-in region (`[[grid_origin]]`, `[[grid_size]]`) and their vertex attributes through `[[stage_in]]`, which need `setStageInRegion` and a compute stage input descriptor. Metal 4 has neither (`MTL4ComputeCommandEncoder`, `MTL4ComputePipelineDescriptor`), so on the Metal 4 backend the kernels ran with undefined origin and size: Driveclub's 512 lens droplet sprites (a geometry shader) were all degenerate with NaN colours, or dozens of them stacked onto one spot, a dark flickering blob.
- **Implementation**:
  - `EmitFetch` translates the fetch shader of an LS or ES inline (as for a V# Metal's vertex fetch cannot read): its buffer loads read the vertex buffers with GCN's stride, offsets, bounds and number formats, so the kernel has no vertex attributes.
  - `TakeStageInRegionFromBuffer` replaces the `[[grid_origin]]` / `[[grid_size]]` entry point arguments of every TessVertex kernel with `const device uint* spvStageInRegion [[buffer(GCN_TESS_STAGE_IN_REGION_SLOT)]]` (origin x, y, z, size x, y, z, the `MTLStageInRegionIndirectArguments` layout) and locals of the same names; conversion fails if a `[[stage_in]]` input is left.
  - The renderer binds those six words for each LS / ES dispatch (direct draws: bytes; indirect geometry draws: the words `bb_gs_prep` writes), on both backends; `GnmBackend::SetStageInRegion` / `SetStageInRegionIndirect` and the compute stage input descriptors are gone.

### 6.5 Sampler LOD Bias in the Shader
- **Files**:
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` (`gcn_profile::needs_sampler_lod_bias`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/profile.h` (`Profile::needs_sampler_lod_bias`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/specialization.h` (`SamplerSpecialization::lod_bias`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`PatchImageSampleArgs`, `PatchImageArgs`)
  - `3rdparty/gcn-recompiler/src/api/gcn_recompiler.cpp` (`ToProfile`, `SpecHash`)
  - `3rdparty/gcn-recompiler/src/api/gcn_shader_cache.cpp` (format version 13)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_resources.mm` (`SamplerAppliesLodBias`)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_draw.mm` (renderer init, `GetSampler`)
  - `tests/gnm_metal_test/sampler_lod_bias.mm`, `tests/gnm_metal_test/sampler_lod_bias_shader.mm`
- **Rationale**: shadPS4 passes the S# `LOD_BIAS` to `VkSamplerCreateInfo::mipLodBias`. The Metal equivalent, `MTLSamplerDescriptor.lodBias`, exists from macOS 26 only, and Apple7 GPUs (M1) accept it and ignore it: a sampler with bias +1.25 still reads level 0. Titles bias detail textures and blurred reflections through the S#, so on those hosts the textures were sampled at the wrong level.
- **Implementation**:
  - At renderer start `SamplerAppliesLodBias` draws one pixel with a sampler whose `lodBias` is 1 and checks that level 1 is read. When it is not (or before macOS 26), the renderer sets `gcn_profile::needs_sampler_lod_bias` and clears the bias of the sampler states it creates, so the bias is applied once.
  - With the flag, `PatchImageSampleArgs` adds the S# bias the way Vulkan adds `mipLodBias`: an implicit-LOD sample gets it as (or added to) its bias operand, an explicit LOD (`_L`, `_LZ`) is offset by it, and the derivatives of a `_D` sample are scaled by `2^bias`, which moves their LOD by the bias. Gathers read one level and are unchanged.
  - `SamplerSpecialization::lod_bias` holds the raw S# field when the flag is set (0 otherwise), so draws with another bias get their own permutation only on those hosts; `SpecHash` and the shader cache format (version 13) include it. The flag is part of `gcn_profile`, which the runtime shader cache key already hashes.

### 6.6 TessEval Pull Variant for Compute Tessellation
- **Files**:
  - `3rdparty/gcn-recompiler/src/api/gcn_msl.cpp` (`MakeTessEvalPull`, `gcn_compile_tess_shaders_msl`, `gcn_free_tess_shaders_msl`)
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` (`gcn_tess_shader_set.vs_pull_msl`, `GCN_TESS_DOMAIN_BUFFER_SLOT`)
  - `3rdparty/gcn-recompiler/tests/tess_gs_smoke.mm` (`CheckTessEvalPull`)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_tessellator.{h,mm}`, `ps4_gnm_draw.mm` (`GetTessPipelines`, `EncodeTessDraw`, `FlushPendingTess`)
- **Rationale**: Metal 4 has no hardware tessellation (`MTL4RenderCommandEncoder` has no `drawPatches`, `MTL4RenderPipelineDescriptor` no tessellation state). On that backend the renderer tessellates with compute kernels, a port of Microsoft's D3D11 tessellator reference (MIT licence, notice in `ps4_gnm_tessellator.mm`), and draws the resulting triangles with an ordinary indexed draw. The TessEval stage then cannot be a `[[patch(...)]]` post-tessellation vertex function.
- **Implementation**:
  - `MakeTessEvalPull` derives a plain vertex function from the TessEval MSL: the `[[ patch(...) ]]` attribute is dropped, and the `[[position_in_patch]]` (`float3` triangles, `float2` quads) and `[[patch_id]]` entry point arguments become locals read from `const device float4* spvTessDomain [[buffer(GCN_TESS_DOMAIN_BUFFER_SLOT)]]` at `[[vertex_id]]`: `(u, v, w, as_type<float>(patch))`.
  - `gcn_compile_tess_shaders_msl` returns it as `vs_pull_msl` next to `vs_msl`; the renderer compiles `vs_msl` with hardware tessellation (Metal 3) and `vs_pull_msl` without it (Metal 4).
  - `tests/gnm_metal_test/tessellator.mm` (`go test ./pkg/runtime -run TestMetalComputeTessellator`) draws the same patches with Metal 3's `drawPatches` and with the compute tessellator, directly and through `Metal4Backend`, and requires identical images and vertex counts.

### 6.7 Lane Index of `v_readlane` in Predicated Wave64 Code
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/predicate_wave64_pass.cpp`
  - `tests/gnm_metal_test/wave_waterfall.mm` (`go test ./pkg/runtime -run TestGcnWaveWaterfall`)
- **Rationale**: the lane operand of `v_readlane` is scalar state. In predicated code a lane that has left the region no longer updates its copy, while `LowerWaveOpsPass` takes the lane index from the subgroup's lane 0. In GCN's waterfall loop (`s_ff1_i32_b64` over the lanes left, `v_readlane`, `v_cmp`, `s_andn2_b64`) with three or more different values this picked an already finished lane forever and hung the GPU.
- **Implementation**: `PredicateWave64Pass` takes a non-immediate lane operand from a lane that satisfies the predicate (`ReadFirstLane(lane, P)`).

### 6.8 Lane Reads Kept Per Subgroup by a Boolean Dependency
- **Files**: `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/lower_wave64_pass.cpp` (`ReachesAny`)
- **Rationale**: `LowerWaveOpsPass` leaves a `ReadLane` per subgroup when its lane index comes from a ballot that is in the subgroup's own layout. The dependency walk also followed booleans (select and predicate conditions), which carry no lane layout. In a Hogwarts Legacy froxel light shader (`0x2002dd2000`) this kept the lane reads of waterfall loops per subgroup: for lanes 32-63 the read was out of range, no lane matched and the loop did not end.
- **Implementation**: `ReachesAny` does not follow arguments of type `U1`.
- **Test**: no synthetic shader reproduces it yet; checked by translating the dumped game shader.

### 6.9 Cull Distances Emulated with Clip Distances
- **Files**: `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/spirv_emit_context.cpp` (`DefineVertexBlock`), `spirv_emit_context.h`, `emit_spirv_context_get_set.cpp`
- **Rationale**: Metal has no cull distances. SPIRV-Cross wrote `out.gl_CullDistance[i]` into a vertex output without such a member, so every vertex shader exporting one failed to compile and its draws were skipped (Hogwarts Legacy).
- **Implementation**: no `CullDistance` builtin is declared. Each cull distance is written to a clip distance slot the shader does not use, as `-2^-60` when negative and `1.0` otherwise. A primitive with all vertices outside is clipped away; with mixed signs it stays whole except for a sliver far below rasterizer precision. More than eight clip and cull distances together (above the hardware limit) assert.
- **Test**: `tests/gnm_metal_test/cull_distance.mm` (`TestGcnCullDistance`).

### 6.10 Render Target Index from Geometry Shaders
- **Files**: `3rdparty/gcn-recompiler/src/api/gcn_spirv_geometry.cpp` / `.h`, `gcn_msl.cpp`, `include/gcn_recompiler.h` (`GcnGsShaderSet.writes_layer`)
- **Rationale**: the geometry emulation rejected a `Layer` output ("output builtin 9"), so every draw of such a shader was skipped (Hogwarts Legacy).
- **Implementation**: the layer gets its own record slot after the varyings, and the pass-through vertex function returns it as `[[render_target_array_index]]`. The host sets the pipeline's input topology and a render target array length on the pass; Metal adds the index to each attachment's slice, like `CB_COLOR_VIEW.SLICE_START`.
- **Test**: `gcn_tess_gs_smoke` (`TestGsLayer`).

### 6.11 Bounded Dynamic Image Table Indices
- **Files**: `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/srt.h`, `flatten_extended_userdata_pass.cpp`, `resource_patching_pass.cpp`, and `3rdparty/gcn-recompiler/tests/srt_reads.cpp`.
- **Rationale**: a scan of a bounded index buffer counted indices whose entire T# lay outside the descriptor buffer. Those indices load a zero descriptor and need no bound texture, but could exhaust the eight-entry lowering limit and replace all valid reads of the table with the null image. In Hogwarts Legacy this changed the lighting shader permutation between frames.
- **Implementation**: for recognized byte-offset-then-right-shift expressions, the SRT scan excludes only indices for which every descriptor dword is out of range. It retains partially in-range entries and models the byte-offset wrap before the shift. Indexed descriptor copies and their comparisons use the same masked dword offset. The scan identity includes the table and offset parameters; capture read discovery still records the full index scan and in-range descriptor reads. Other offset forms retain the previous conservative scan.
- **Test**: `gcn_srt_reads` checks out-of-range values, partially in-range descriptors, wrapped offsets, and captured read ranges. The affected shader is also compiled from recorded Hogwarts registers and guest memory.
- **Larger tables**: the SRT index scan retains up to 16 distinct values; specialization reserves the exact number of reachable entries up to 16, avoiding unused image slots. Bounds above 16 still use the existing unsupported-table path instead of silently truncating. Bit-scan bounds no longer cap a 32-bit mask to the binding limit or infer a Phi's bound from only one incoming value; a zero mask is handled conservatively. `gcn_srt_reads` covers the bucket boundaries, overflow and bit positions 8 and 31. The later expansion of the stage image-resource limit is documented in 6.12.

### 6.12 Stage Image Resource Capacity and Specialization Masks
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/resource.h` (`NUM_IMAGES`, `ImageResourceList`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/info.h` (`ImageTableList`, `MaxImageTables`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/specialization.h` (`StageSpecialization::MaxStageResources`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`Descriptors::Add`)
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` and `src/api/gcn_recompiler.cpp` (draw-slot masks)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_shader_cache.mm` (mask indexing)
  - `src/api/gcn_shader_cache.cpp` (format version 15)
- **Rationale**: Hogwarts' deferred-lighting shader has two independently indexed T# tables with 10 reachable entries each. After other images were reserved, the fixed 64-image vector rejected both tables and lowered their reads to the null image. The later diagnostic called this a missing bound even though the measured bound was 10; the actual cause was exhausted image slots.
- **Implementation**: The per-stage image-resource ceiling is 128. `ImageResourceList` keeps 64 inline elements so common shaders do not allocate extra descriptor storage, and grows only for shaders that exceed that count. Resource insertion reports a compile error at the explicit limit rather than overflowing the container. The specialization bitset now rounds the 56 buffer plus 128 image slots to 192 bits; the C API and runtime shader-cache indexes carry three 64-bit words, and the three-word API requires `GCN_RECOMPILER_API_VERSION` 2. Dynamic image-table metadata keeps eight inline entries and grows to a hard limit of 128 tables, so the three additional runtime tables in shader `0x2000d7e000` no longer become null-image reads. Table-count cache decoding is bounded at 128 tables and at most three bounds per table; shader-cache serialization version is 15.
- **Constraint**: This is a resource-object limit. `ImageResource::NumBindings` can map one image resource to multiple Metal texture arguments for dynamic mip storage, so the generated shader's actual `msl_num_textures` still needs checking against the host device limit. Dynamic tables whose sound draw-specific bound exceeds 16 remain unsupported by the separate index-scan limit described in 6.11.

### 6.13 Contiguous-Run Dynamic T# Table Lowering and Conditional Table Sampling
- **Files**:
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` (`gcn_image_table_kind` `GCN_IMAGE_TABLE_BITSCAN`, `GCN_IMAGE_TABLE_SCALAR_INDEX`, `GCN_IMAGE_TABLE_RUNS`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/info.h` (`ImageTableKind::Runs`, `MaxImageTableRunRecords`, `ImageTableBound::Entries`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/srt.h`, `flatten_extended_userdata_pass.cpp` (`SrtOp::CollectTableRuns`, `SrtOp::CopyRunDwords`, `ForEachSrtTableRead`, `RunSrtProgram`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/resource_patching_pass.cpp` (`EvalKnownBits`, `IsIAddWithImm`, `CanLowerAsTableRuns`, `LowerDynamicImageTable`, `PatchImageSampleArgs`, `PatchImageArgs`, `ResourcePatchingPass`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/opcodes.inc`, `ir_emitter.h`, `ir_emitter.cpp`
  - `3rdparty/gcn-recompiler/src/shader_recompiler/backend/spirv/spirv_emit_context.h` (`EmitContext::EmitConditionalValue`), `emit_spirv_instructions.h`, `emit_spirv_image.cpp`
  - `3rdparty/gcn-recompiler/tests/srt_reads.cpp` (`TableRuns`)
  - `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_draw.mm` (`TableEntryCounts::kMax = 128`, `LogTableEntries`)
- **Rationale**: Titles such as Hogwarts Legacy store dynamic T# tables in large fixed-size descriptor buffers (up to 784 records in `CS 0x2000dc3800` and 640 records in `CS 0x2002dd2000`) where a handful of active entries are followed by hundreds of identical default padding descriptors (e.g., 18 contiguous runs across 784 records). When index chains pass through wave/loop Phis or `Undef`, index-source scans cannot prove a small bound, leaving reads lowered to the null image. Furthermore, emitting all cloned table samples unconditionally before `OpSelect` executes dozens of redundant texture fetches per invocation.
- **Implementation**:
  - Added `ImageTableKind::Runs` as a general fallback when no index-source bound yields at most `SrtMaxTableIndices` entries and the T# buffer record count fits within `MaxImageTableRunRecords` (8192). `EvalKnownBits` and `IsIAddWithImm` prove constant dword alignment (`rem`), stride (`stride_dw >= nd`), and non-wrapping 32-bit offset arithmetic across `offset0 = rem + k * stride_dw`.
  - `SrtOp::CollectTableRuns` scans the bounded descriptor range at the CPU snapshot (in 64-slot chunks when `stride_dw == nd`, falling back to per-dword reads otherwise or on partial read failures), splits on all-zero records, and merges consecutive identical `nd`-dword descriptors into `[start_dw, end_dw]` inclusive run bounds (up to `SrtMaxTableIndices`, overflowing cleanly with `~0u`). Unused trailing slots store sentinel `[1, 0]` so `!sharp` stays true and `StageSpecialization::IsCompatibleWithCapacity` can reuse larger-capacity permutations while `offset0 >= 1u && offset0 <= 0u` evaluates false in the shader.
  - `SrtOp::CopyRunDwords` copies the representative T# dwords from `start_dw`, and `ForEachSrtTableRead` reports both the full scanned descriptor span and active run descriptor reads to `ResolveFlatHazards`. `LowerDynamicImageTable` disambiguates `TableKey` by `(kind, image_flags, rem)`, checks `NUM_SAMPLERS` headroom when `sampler_per_entry` is active, and selects by unsigned `[cmp_start, cmp_end]` comparison.
  - Added an optional trailing `U1` guard condition to non-implicit-LOD image opcodes (`ImageSampleExplicitLod`, `ImageSampleDrefExplicitLod`, `ImageGather`, `ImageGatherDref`, `ImageQueryDimensions`, `ImageRead`) and `EmitContext::EmitConditionalValue` (`OpSelectionMerge` + `OpBranchConditional` + `OpPhi`), returning zero without executing the fetch when the run predicate is false (implicit-LOD and gradient ops remain unguarded to preserve derivative uniformity).
  - Synced C enum `gcn_image_table_kind` (fixing stale values for `BitScan`/`ScalarIndex` alongside `Runs`) without altering struct sizes (`kFormatVersion = 15` unchanged), and raised `TableEntryCounts::kMax` in `ps4_gnm_draw.mm` from 8 to 128 so shaders with more than 8 dynamic tables report per-table counts without aliasing slot 7.
- **Test**: `gcn_srt_reads` (`TableRuns()`, including run merging, zero-gap splits, trailing partial-slot bounds, `[1, 0]` padding sentinels, `ForEachSrtTableRead` read ranges, and overflow cases, plus non-overlapping flat layout updated for `SrtMaxTableIndices = 64`), verified alongside Hogwarts Legacy captured-pass Metal replay (`different=0` with conditional `if (...)` sample guards in dumped MSL).

### 6.14 Pooled and Shared Dynamic T# Tables
- **Files**: `include/gcn_recompiler.h` (`gcn_compile_desc::pool`, `pool_count`), `src/api/gcn_recompiler.cpp` (`TableCapacity`, `LostTable`, `gcn_compile`, `gcn_shader_find_compatible`, `gcn_shader_find_compatible_flat`), `src/shader_recompiler/info.h` (`ImageTableResource::SameTable`, `PoolsTableCapacity`, `t_table_capacity`, `Info::PadTableEntries`), `src/shader_recompiler/ir/passes/srt.h`, `flatten_extended_userdata_pass.cpp`, `resource_patching_pass.cpp` (`DynamicImageTables::group_scans` / `group_union`, the planning pass of `LowerDynamicImageTable`), `tests/srt_reads.cpp`. Runtime side: `GetShader` in `ps4_gnm_draw.mm`.
- **Rationale**: a permutation had exactly the entries its first draw reached. Tables that grow and shrink independently make incomparable combinations, so a program with ten tables (Hogwarts Legacy, `CS 0x2002dd2000`) got a permutation per combination, hit the renderer's cap of 48 and lost dispatches. Ten tables also did not fit the 128 image slots together, although several of them read the same T# records through different index buffers. Finally, the lookup ran the SRT program of every permutation whose layout differs from the first one's, for every draw.
- **Implementation**:
  - *Shared tables*: sites that read the same records (table buffer, first dword, stride, dword count, offset mask, image flags) through different index scans share one table over the union of their indices (`SrtOp::MergeIndices`). A planning pass over the sites finds the scans, the unions are appended to the SRT program, then the sites are lowered. A union of more than `MaxImageTableEntries` indices keeps a table per scan.
  - *Pooled capacity*: a further permutation is translated with the existing ones (`gcn_compile_desc::pool`). Its `Indexed` and `Runs` tables get room for the entries any of them has; a table that outgrew the pool gets the next of 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64. The draw's own entries come first and the rest of the image slots goes to the tables in order; a pooled translation that loses a table (slots) is repeated without the pool. No pool is used for the first permutation, so a program whose tables never grow keeps exact sizes.
  - *Unused entries*: an unused entry of an `Indexed` table used to repeat entry 0, so index 0 matched, and sampled, every one of them. It now copies a zero T# and the unreachable offset `~0u` (`SrtIndexedUnusedIfZero`; the scans put index 0 first and only there). During translation such an entry takes the T# of the first used one (`PadTableEntries`), so that its image type and specialization are the table's; the draw's flattened data is untouched.
  - *Lookup*: `gcn_shader_find_compatible_flat` checks the first shader of the list, the one the renderer used last, against the flattened data it was given and returns it when it fits, before any other permutation's SRT program runs. The capacity pass over shaders of the same layout reuses that specialization instead of running the SRT program again.
  - *Large tables*: `SrtMaxTableIndices` / `MaxImageTableEntries` is 128 (a contiguous-run table of Hogwarts Legacy has 65 runs). `PreferredImageTableEntries` (64) stays the limit for choosing a bound and for unions; a site for which every bound has more takes its smallest bound up to 128 and is lowered in a second round (`DynamicImageTables::allow_large`), so that a large table cannot take the image slots of the small ones.
- **Cost**: a small draw can run on a permutation with more entries than it needs (more texture binds, one compare per unused entry and site).
- **Test**: `gcn_srt_reads` (`UnusedIndexedEntries`, `MergedIndices`); `captured_pass_replay` of eight recorded Hogwarts Legacy passes (`CS 0x2002dd2000`, `0x2000dc3800`, `0x2002d1f000`, `0x200286a000`, `0x2000cf2000`, `PS 0x20009e0000`) reproduces every output byte with the shared tables. The replays bind only the textures their captures recorded; live coverage is the gameplay run.

### 6.15 RectList Expansion of Indirect Draws
- **Files**: `src/api/gcn_rectlist.cpp`, `include/gcn_recompiler.h` (`gcn_rectlist_msl`).
- **Rationale**: an indirect RectList draw has a vertex count only the GPU knows, so the CPU cannot build the capture index of every vertex. The renderer drained the GPU once per such batch to read the count (Hogwarts Legacy: 57 ms per frame).
- **Implementation**: the expansion shader's params buffer gets a second word, `sequential`. When it is not 0, vertex k of the draw has capture index k and the slots buffer is not read. Everything else (corner choice, fourth vertex, output struct) is unchanged. The renderer's `rect_list_prep` kernel writes the params and both indirect argument records.
- **Test**: `TestMetalIndirectRectList` draws records through `rect_list_prep`, the real capture and expansion shaders of a GCN vertex shader and both Metal backends, and checks the pixels, the dropped incomplete rectangle, the start instance and the overflow count.

### 6.16 More Images Than Metal Texture Slots
- **Files**: `src/shader_recompiler/resource.h` (`NUM_IMAGES` 512), `info.h` (`MaxImageTables`), `src/api/gcn_msl.cpp` / `.h` (`Convert`, `ConvertOnce`), `include/gcn_recompiler.h` (`gcn_image_binding::msl_arg_index`, `GCN_STAGE_RESOURCE_MASK_WORDS` 9), `src/api/gcn_recompiler.cpp`, `src/api/gcn_shader_cache.cpp` (format 16), `tests/tess_gs_smoke.mm`, `CMakeLists.txt`. Runtime side: `Binder::ArgTexture` and `BindStage` in `ps4_gnm_draw.mm`, `UseResource` of the backends.
- **Rationale**: Metal has 128 texture slots per stage. Hogwarts Legacy's tile lighting (`CS 0x2002dd2000` and its variants) reaches more T# table entries than that when many lights and reflection captures are near; the tables that no longer fitted read the null image. In the cold session `B2` the same shaders reached 345 valid entries (nine tables of 37 to 40), hence 512 and not 256.
- **Implementation**: a stage with more than 128 textures is converted again with its sampled images of the highest bindings (the T# table entries come last) in the descriptor set 0 argument buffer that already holds excess storage buffers. Storage images and arrays of mip levels keep slots. An entry is the texture's `gpuResourceID`, 0 for no texture; the renderer makes the textures resident with `useResource` (Metal 3) or keeps them alive with the command buffer (Metal 4). A stage with at most 128 textures is unchanged.
- **Test**: `gcn_tess_gs_smoke` (`TestTextureOverflow`): 512 textures, the sum is computed on the GPU, with an unbound slot and an empty entry, both of which must read 0.

### 6.17 Depth Compares on Color Formats (not changed)
Hogwarts Legacy binds 1x1 RGBA8 T#s to depth-compare instructions. No authoritative description of the hardware result was found (Mesa's comparison fixups cover depth formats only). Forcing a compare of the red channel instead changed no byte of the recorded passes that contain such reads, so the translation was left as it is: what the hardware returns there is unknown, not verified.

### 6.18 Image Atomics as Texture Atomics
- **Files**: `src/api/gcn_msl.cpp` (`HasOp`, `ConvertOnce`), `tests/tess_gs_smoke.mm`. Runtime side: `AtomicUsage`, `Entry::atomic` in `ps4_gnm_resources.mm`.
- **Rationale**: for MSL older than 3.1 SPIRV-Cross emulates image atomics through a buffer over the texture's memory, at a slot of its own that the renderer does not know. Three Hogwarts Legacy pixel shaders wrote through an unbound buffer: ignored on Metal 3, a GPU address fault on Metal 4, after which Metal discarded all further work.
- **Implementation**: a shader with `OpImageTexelPointer` is converted for MSL 3.1, which has texture atomics; all others keep their version. R32Uint / R32Sint storage textures are made with `MTLTextureUsageShaderAtomic`. `MTLTexture.usage` does not report that bit, so the cache entry remembers it.
- **Limits**: an atomic on an integer view of a target of another format has no such usage.
- **Test**: `gcn_tess_gs_smoke` (`TestImageAtomic`, run on the GPU), `TestMetalRenderedVolume` (the texture is not remade).

### 6.19 Redundant `v_readfirstlane` in Loops
- **Files**:
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/uniform_readfirstlane_pass.cpp` (new)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/ir/passes/wave_uniformity.h` (`uniform_phis`)
  - `3rdparty/gcn-recompiler/src/shader_recompiler/recompiler.cpp`
  - `tests/gnm_metal_test/wave_waterfall.mm` (`go test ./pkg/runtime -run TestGcnWaveWaterfall`)
- **Rationale**: one `v_readfirstlane` in a divergent loop makes `PredicateWave64Pass` run the loop in lock step over the whole workgroup, with two threadgroup barriers per branch. The tile lighting of Hogwarts Legacy (`CS 0x2002a2e800` and its variants, Unreal Engine 4) reads its light index that way, although the index comes from a read-only buffer addressed by the workgroup id and the loop counter. `WaveUniformity` did not see it, as it takes every phi for divergent.
- **Implementation**: `UniformReadFirstLanePass` runs on the unstructured SSA program. The phi of a loop header counts as uniform when the loop is natural, has one entry edge, is entered with a uniform value, and all back edges bring the same uniform value; a value computed from it counts only inside that loop, as lanes leave it in different iterations. A `v_readfirstlane` of such a value is replaced by the value. Only wave64 compute shaders that run as 32-wide subgroups are affected.
- **Limits**: with EXEC empty at the read, GCN returns lane 0's register, which can be older; no active lane can use it. LDS reads stay divergent (`CS 0x200286a000`, `0x2000c71000`).
- **Result** (Hogwarts Legacy, M4 Max, 1920x1080): 68 threadgroup barriers -> 0 in the translated `0x2002a2e800`.

### 6.20 `has_bitwise_xor` in `gcn_shader_info`
- **Files**:
  - `3rdparty/gcn-recompiler/include/gcn_recompiler.h` (`gcn_shader_info::has_bitwise_xor`)
  - `3rdparty/gcn-recompiler/src/api/gcn_recompiler.cpp` (filled from `Info::has_bitwise_xor`)
  - Runtime side: `IsBufferFill` in `pkg/runtime/modules/libSceGnmDriver/ps4_gnm_buffer_fill.h`; test `tests/gnm_metal_test/volume_target.mm` (`go test ./pkg/runtime -run TestMetalRenderedVolume`)
- **Rationale**: shadPS4 takes a compute shader that writes CMASK/HTILE without reading it for a metadata clear only when the shader has no XOR (`Rasterizer::IsComputeMetaClear`): tiled metadata addressing XORs, a clear does not. `Info::has_bitwise_xor` was collected (and kept in the shader cache) but not reported. Hollow Knight: Silksong clears CMASK with a shader that reads a 16-byte value and a 4-byte size; the renderer's fill test allowed one constant input only (it rejects Hogwarts Legacy's sort stages), so the clear was not taken and the menu stayed black.
- **Implementation**: the API reports the flag; the runtime accepts more than one small constant input for a fill only from a shader without XOR. Nothing else in the translation changes.

### 6.21 `gcn_shader_release_code`
- **Files**: `include/gcn_recompiler.h`, `src/api/gcn_shader_cache.cpp`. Runtime side: `ps4_gnm_shader_cache.mm`, `FinishShader` in `ps4_gnm_draw.mm`.
- **Rationale**: the renderer's translation cache kept every entry's SPIR-V and MSL in memory although its templates only serve the compatibility check (Hogwarts Legacy: about 290 MB together with the copies of the shaders in use). To bound that memory the cache was limited to 160 MB on disk, less than one area of the game needs, so every session evicted and translated shaders again.
- **Implementation**: frees the SPIR-V and optionally the MSL of a shader; nothing else in it refers to them. Linking (tessellation, geometry, RectList) needs the SPIR-V and is not called for such shaders.
- **Test**: `go test ./pkg/runtime -run TestMetalShaderStore`.

### 6.22 Neo (PS4 Pro) F16 Instructions, D16 Samples, SDWA and DPP
- **Files**: `frontend/opcodes.h`, `frontend/format.cpp`, `frontend/decode.cpp`, `frontend/instruction.h`, `frontend/translate/{translate,vector_alu,vector_memory}.cpp`, `frontend/translate/translate.h`, `ir/passes/resource_patching_pass.cpp`.
- **Rationale**: Wipeout Omega Collection (CUSA07671) has its own shaders for PS4 Pro, written with 16-bit floats throughout. Nearly all of them failed to translate, and those that did had wrong colors.
- **Implementation**:
  - VOP1 84-88 and 91-97 (`V_RCP_F16` ... `V_COS_F16`), VOP2 54-56 (`V_MAC_F16`, `V_MADMK_F16`, `V_MADAK_F16`), `V_MAD_F16` and the F16 compares, calculated in F32 like the F16 instructions that were there. The numbers are those of the GFX10 encoding, which the known ones (84, 85) match. The title's code confirms the ones it uses (84, 86-88, 91, 55): reciprocal roots follow dot products, `log`-`mad`-`exp` sequences, and a `V_MADMK_F16` literal of 0.299. 85, 92-97, 54 and 56 follow from the numbering alone.
  - `GetSrc16` / `SetDst16`: SDWA word selects (they were ignored), F16 literals (read as F32 bits), `VCC_HI`. `V_CVT_F32_F16` uses `GetSrc16`, so its sign modifiers apply to the half. `V_MOV_B32` and `V_CNDMASK_B32` with SDWA move bits; they converted the value to F16. `V_MAD_MIXLO_F16` / `V_MAD_MIXHI_F16` clamp.
  - Compares with SDWA write the mask their `SD`/`SDST` fields name. The decoder set it as `dst[0]`, which the compares do not use, so every mask went to VCC. The title's checkerboard resolve then read descriptor words as lane masks.
  - `IMAGE_SAMPLE*` and `IMAGE_GATHER4*` with D16 pack two components per VGPR, as `IMAGE_LOAD` did already. A sample with A16 addresses fails to translate (not seen).
  - DPP quad permutes that broadcast one lane (`[n,n,n,n]`, all row and bank masks) read that lane of the quad. Other DPP forms are still reported and not done.
- **Test**: `TestGcnF16` runs the instruction words on the GPU (one-operand instructions through SDWA selects, literals, MAD forms, compare (VCC and SDWA mask), clamp, DPP, MOV). D16 samples have no unit test; they are covered by the game runs on both Metal backends.

### 6.23 Border Colors of the Table (`TA_BC_BASE_ADDR`)
- **Files**: `include/gcn_recompiler.h` (`gcn_runtime_info.ta_bc_base`), `src/api/{gcn_recompiler,gcn_shader_cache}.cpp`, `src/shader_recompiler/{runtime_info,specialization}.h`, `src/shader_recompiler/recompiler.cpp`, `ir/passes/{ir_passes.h,resource_patching_pass.cpp}`.
- **Rationale**: Metal samplers only have black and white borders, and a custom one was black. Wipeout Omega Collection's shadow cascades have a border of FLT_MAX (lit): everything outside of them was in shadow.
- **Implementation**: `CustomBorder` (axes and color, read from the table with the guest reader) is part of `SamplerSpecialization` and its hash. Samples of 2D images and 2D arrays return the color where a coordinate is outside of [0, 1] on a border axis; the renderer makes those samplers clamp to the edge. The table address comes from `TA_BC_BASE_ADDR` (graphics) and `TA_CS_BC_BASE_ADDR` (compute). The last half texel is not blended with the border. Depth comparisons, multisampled, integer, 1D, 3D and cube images are not covered. Cache format 17.
- **Test**: `TestGcnSamplerLodBiasInShader` (`CheckCustomBorder`: the color and the coordinate test are in the MSL, which compiles, and the color is part of the specialization only for a border sampler).

### 6.24 The Neo ID Buffer (`PA_CL_OBJPRIM_ID_CNTL`)
- **Files**: `include/gcn_recompiler.h`, `api/gcn_recompiler.cpp`, `runtime_info.h`, `resource.h`, `recompiler.cpp`, `backend/spirv/{emit_spirv,emit_spirv_special,spirv_emit_context}.{cpp,h}`.
- **Rationale**: With `ADD_PIPED_PRIM_ID` set, the PS4 Pro writes an object ID plus the number of the primitive into MRT7, per sample and without an export of the pixel shader. Checkerboard resolves tell edges by it (Wipeout Omega Collection). The target stayed empty, so every pixel seemed to belong to one object. `PA_CL_OBJPRIM_ID_CNTL` (0xA20D) and its fields are in the public GFX9 headers (Linux, Mesa). That register 0xC248 is the object ID follows from the title: it counts up by 0x10000 per draw, and public headers have no such register there. 31 bits are what developers describe for the Pro.
- **Implementation**: `HwFragmentRuntimeInfo::obj_prim_id` is set when the register has that form and MRT7 is a bound 32-bit UINT target. The fragment prologue stores `(object_id + PrimitiveId) & 0x7FFFFFFF` to location 7, and `Info::mrt_mask` gets bit 7. `object_id` is a new last member of the push constants.
- **Limit**: a quad or rectangle is two triangles here and has two IDs. `OBJ_ID_SEL` and `EN_32BIT_OBJPRIMID` are not implemented (not seen): the target is not written then.
- **Test**: `TestMetalIdBuffer`.
