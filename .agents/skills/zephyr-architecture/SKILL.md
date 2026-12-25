---
name: zephyr-architecture
description: Analyze Zephyr RTOS architecture and teach it in Japanese by tracing pinned source, Kconfig, Devicetree, kernel state, CPU registers, and reproducible GDB/HIL observations. Use before explaining or extending Zephyr architecture chapters, comparing RISC-V and Cortex-M, or reviewing embedded OS design assumptions.
---

# Zephyr architecture analysis

## Scope and learning contract

- Use the project's `west.yml` revision as the source of truth; currently Zephyr v4.3.0. Do not silently use main/latest. Record the actual resolved commit (`git -C ../zephyr rev-parse HEAD`) and target's generated config if available.
- Audience: embedded C / BSP / HAL developer learning RTOS internals. Explain every new term, API argument, internal field, assembly operand, bitfield and hardware register before relying on it. Japanese prose; code and source identifiers unchanged; English comments in new code.
- Use [the analysis and specification review template](references/analysis-template.md) before tracing code. Begin with a concrete observable behavior from `app/src/main.c`. Separate API contract, common kernel, architecture port, SoC, board and device driver. Distinguish compile-time selection from runtime execution.
- Ask the learner to predict the next state before giving the explanation. Show before/after values, why they change, and common failure cases. Do not just enumerate functions.
- For actual workplace material, use only sources authorized for the environment; do not publish proprietary code, logs or identifiers.

## Repeatable analysis workflow

1. **Specify first.** Write the behavioral question, initial state, expected output, normal/error/boundary cases, and what would disprove the explanation. Decide whether the target is RV64 QEMU, M33 QEMU, RA4E2, or all three. Mark assumptions.
2. **Check sources.** Read the actual declaration/macro expansion, implementation, callers and architecture-specific implementations; follow relevant `#if`, Kconfig and DTS bindings. Use official architecture specifications for CPU semantics. Cite pinned paths, symbols, and line ranges when stable. Resolve the same function name in the correct architecture.
3. **Resolve the build.** Inspect `build/<target>/zephyr/.config`, `zephyr.dts`, `zephyr.map`, `zephyr.elf`, and if needed `compile_commands.json`. Never infer that a driver or branch is active merely because its source exists.
4. **Build a minimal trace.** Give commands using the existing `scripts/lab.sh`, exact breakpoints (with symbol discovery fallback), and read-only register or memory observations. State which breakpoints repeat, are inlined, or require a fresh boot. Define expected observations; separate source-verified predictions from logs actually collected. Avoid long stops in timing tests.
5. **Explain at two levels.** Give a short mental model, then a state transition/call graph and annotated code/assembly walkthrough. Compare same behavior across RV64/M33; distinguish secure state, privilege, exception context and memory protection.
6. **Review before delivery.** Check terminology, each source link/symbol and config condition, logical order, API return values, races/timeouts/edge conditions, and reproducible instructions. Mark unverified details. If independent reviewers are requested, let them check without the author's conclusions and fix issues before repeating.
7. **Record evidence.** Use `docs/architecture/` for lessons; include evidence status, target, revision, predicted vs observed, and a short self-test with answers. Use `hil/fpb-ra4e2.yml` for ordered hardware checkpoints and RTT strings only when a hardware test is needed. Never launch writing automatically: match ELF and require authorized FLASH run using the private caller. Preserve raw RTT logs.

## Chapter template

- Learning outcome / prior knowledge; why a BSP engineer cares.
- Exact source anchors; relevant .config/DTS and API inputs.
- Diagram and chronological trace; before/after state table.
- RV64 vs M33 (and board-specific differences); register bits and assembly operands.
- GDB steps and expected vs observed outputs; common misinterpretations and failure paths.
- Exercises to predict and verify; separate answers; evidence and limitations.
- Completion gate: terms defined, links valid, branches qualified, no invented execution evidence.

Start at [the course index](../../../docs/architecture/README.md) and reuse the existing build/debug guides.
