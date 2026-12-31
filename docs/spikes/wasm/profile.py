#!/usr/bin/env python3
"""Splits a Node/Chrome .cpuprofile of the vCPU thread into where the time went.
usage: profile.py FILE.cpuprofile [SECONDS-BEFORE-END-START SECONDS-BEFORE-END-STOP]
Each sample is classified by its call stack: translating or instantiating; device emulation (an MMIO
access); block lookup; then by the innermost executor on the stack, a compiled block (a function of a
per-block module, which has no name) or the interpreter, as that code itself or a helper it called."""
import collections, json, re, sys

prof = json.load(open(sys.argv[1]))
nodes = {n["id"]: n for n in prof["nodes"]}
parent = {c: n["id"] for n in prof["nodes"] for c in n.get("children", [])}
name = {i: n["callFrame"]["functionName"] or "(anon)" for i, n in nodes.items()}

COMPILE = re.compile(r"^(tb_gen_code|tcg_gen_code|instantiate_wasm|instantiate_tb|preload_work)$")
DEVICE = re.compile(r"^(memory_region_dispatch_(read|write)|io_(read|write)x|(do|int)_(ld|st)\d*_mmio\w*|address_space_(read|write|rw)\w*)$")
LOOKUP = re.compile(r"^(helper_lookup_tb_ptr|tb_lookup|tb_htable_lookup|cpu_exec_loop|cpu_exec_setjmp|cpu_exec|cpu_tb_exec"
                    r"|tcg_qemu_tb_exec|call_wasm_tb|get_instance_from_tb|arm_get_tb_cpu_state|cpu_loop_exec_tb)$")
MEMORY = re.compile(r"^(mmu_lookup\w*|do_(ld|st)\w*|helper_(ld|st)\w*|tlb_fill\w*|arm_cpu_tlb_fill\w*|get_phys_addr\w*|probe_access\w*|tlb_set_page\w*)$")
IDLE = re.compile(r"^(emscripten_futex_wait|\(idle\)|__timedwait\w*|qemu_cond_wait\w*)$")


def classify(leaf):
    stack, i = [], leaf
    while i in nodes:
        stack.append(name[i])
        i = parent.get(i)
    if any(IDLE.match(f) for f in stack[:3]):
        return "waiting"
    if any(COMPILE.match(f) for f in stack):
        return "translate and instantiate"
    if any(DEVICE.match(f) for f in stack):
        return "device emulation (MMIO)"
    for depth, f in enumerate(stack):
        if f.startswith("wasm-function["):
            if depth == 0:
                return "compiled guest code"
            if "helper_lookup_tb_ptr" in stack[:depth]:
                return "dispatch: indirect-branch lookup"
            return "compiled: memory slow path" if any(MEMORY.match(g) for g in stack[:depth]) else "compiled: other helpers"
        if f == "tcg_qemu_tb_exec_tci":
            if depth == 0:
                return "interpreter"
            return "interpreter: memory slow path" if any(MEMORY.match(g) for g in stack[:depth]) else "interpreter: helper calls"
    if any(LOOKUP.match(f) for f in stack):
        return "dispatch: loop and block lookup"
    return "other"


end = prof["endTime"]
lo, hi = (end - float(sys.argv[2]) * 1e6, end - float(sys.argv[3]) * 1e6) if len(sys.argv) > 3 else (0, end)
t, cats, selfs = prof["startTime"], collections.Counter(), collections.Counter()
for s, d in zip(prof["samples"], prof["timeDeltas"]):
    t += d
    if lo <= t <= hi:
        c = classify(s)
        cats[c] += d
        selfs[(c, name[s])] += d
total = sum(cats.values())
print(f"{sys.argv[1].rsplit('/', 1)[-1]}: {total / 1e6:.2f} s in window")
for c, d in cats.most_common():
    top = ", ".join(f"{n} {100 * v / total:.1f}" for (k, n), v in selfs.most_common() if k == c and v / total > 0.008)
    print(f"  {100 * d / total:5.1f}%  {c}" + (f"  [{top}]" if top else ""))
