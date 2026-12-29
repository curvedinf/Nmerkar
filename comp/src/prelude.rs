//! The C runtime, prepended to every generated program (C target).
//!
//! The source lives in `../runtime/c/` as real C files so editors, clangd,
//! and `cc` can see it: `NN_*.inc` fragments in order (what the compiler
//! embeds, concatenated) and `prelude.c`, a tooling-only wrapper that
//! `#include`s them so the runtime can be syntax-checked or unit-tested as
//! one translation unit. Edit the fragments; never the order below.
//!
//! Defines the static `op_*` opcode functions dispatched by the run loop
//! gen.rs emits, plus the GC substrate, containers/strings/vectors, threads
//! (spawn/weave), sandbox gates, and the optional Vulkan offload path.

pub const PRELUDE: &str = concat!(
    include_str!("../runtime/c/01_system_includes.inc"),
    include_str!("../runtime/c/02_value_representation.inc"),
    include_str!("../runtime/c/03_execution_context.inc"),
    include_str!("../runtime/c/04_sandbox_capability_state.inc"),
    include_str!("../runtime/c/05_runtime_ceiling.inc"),
    include_str!("../runtime/c/06_garbage_collector.inc"),
    include_str!("../runtime/c/07_shared_vars_and_gc_core.inc"),
    include_str!("../runtime/c/08_context_allocation.inc"),
    include_str!("../runtime/c/09_cell_semantics.inc"),
    include_str!("../runtime/c/10_opcode_implementations.inc"),
    include_str!("../runtime/c/11_typed_array_tensor_matrix.inc"),
    include_str!("../runtime/c/12_container_protocol.inc"),
    include_str!("../runtime/c/13_fmt_print_scan.inc"),
    include_str!("../runtime/c/14_list_dict_chan_atom_ops.inc"),
    include_str!("../runtime/c/15_iterators.inc"),
    include_str!("../runtime/c/16_weave.inc"),
    include_str!("../runtime/c/17_shared_string_helpers.inc"),
    include_str!("../runtime/c/18_shell_ops.inc"),
    include_str!("../runtime/c/19_embedded_regex.inc"),
    include_str!("../runtime/c/20_string_ops.inc"),
    include_str!("../runtime/c/21_sequences.inc"),
    include_str!("../runtime/c/22_vector_ops_bitmap_masks.inc"),
    include_str!("../runtime/c/23_gpu_compute_offloading.inc"),
    include_str!("../runtime/c/24_polymorphic_matrices.inc"),
    include_str!("../runtime/c/25_vector_ops_elementwise.inc"),
    include_str!("../runtime/c/26_vector_operand_normalization.inc"),
    include_str!("../runtime/c/27_data_ops.inc"),
    include_str!("../runtime/c/28_time_ops.inc"),
    include_str!("../runtime/c/29_bloom_filter.inc"),
    include_str!("../runtime/c/30_script_io.inc"),
    include_str!("../runtime/c/31_zero_copy_file_streaming.inc"),
    include_str!("../runtime/c/32_graph_traversal.inc"),
    include_str!("../runtime/c/33_json.inc"),
    include_str!("../runtime/c/34_streaming_sink.inc"),
    include_str!("../runtime/c/35_capability_discovery.inc"),
    include_str!("../runtime/c/36_error_containment.inc"),
    include_str!("../runtime/c/37_detached_threads.inc"),
);

