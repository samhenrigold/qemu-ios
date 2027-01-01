/*
 * Working-set experiment: records the blocks translated in a run and
 * translates a recorded set ahead of time. See accel/tcg/tb-trace.c.
 */
#ifndef ACCEL_TCG_TB_TRACE_H
#define ACCEL_TCG_TB_TRACE_H

void tb_trace_gen(CPUState *cpu, TranslationBlock *tb, int64_t ns);
void tb_trace_invalidated(const TranslationBlock *tb);
/* On @cpu's thread, which has nothing to do: a millisecond of what waits for that. True if there is more now. */
bool tb_trace_idle(CPUState *cpu);
/* Nothing of that while @rest: somebody plays, or nobody looks. */
void tb_trace_rest(bool rest);
/* Before @cpu runs: compiles what the IT_TB_PRELOAD set says will run often. */
void tb_trace_preload(CPUState *cpu);
/* The same for one that runs, which stops for it a moment later. */
void tb_trace_preload_soon(CPUState *cpu);
/* Copies @data, a set: an app's, before it first runs. */
void tb_trace_add(CPUState *cpu, const void *data, size_t len);
/* The recording starts here. */
void tb_trace_forget(CPUState *cpu);
void tb_trace_save(void);
void tb_trace_report(const char *label);

#endif
