/*
 * Working-set experiment: records the blocks translated in a run and
 * translates a recorded set ahead of time. See accel/tcg/tb-trace.c.
 */
#ifndef ACCEL_TCG_TB_TRACE_H
#define ACCEL_TCG_TB_TRACE_H

void tb_trace_gen(CPUState *cpu, TranslationBlock *tb, int64_t ns);
void tb_trace_invalidated(const TranslationBlock *tb);
/* Queues the IT_TB_PRELOAD set for translation on @cpu's thread. */
void tb_trace_preload(CPUState *cpu);
/* Copies @data, a set: an app's, before it first runs. */
void tb_trace_add(CPUState *cpu, const void *data, size_t len);
void tb_trace_save(void);
void tb_trace_report(const char *label);

#endif
