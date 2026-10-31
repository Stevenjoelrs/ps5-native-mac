"""tso_model.py — exhaustive x86-TSO operational model (Sewell et al., x86-TSO,
CACM 2010) extended with weakly-ordered non-temporal stores.

Per thread: a FIFO store buffer (normal stores) and an unordered pool of
non-temporal (NT) stores. Machine steps:
  * a thread executes its next instruction, or
  * the oldest entry of any store buffer is written to memory, or
  * any entry of any NT pool is written to memory (NT stores are not ordered
    with each other or with normal stores).
Instructions:
  ("st", var, val)          normal store -> store buffer
  ("nt", var, val)          movnti       -> NT pool
  ("ld", reg, var)          load: newest own pending store to var (either
                            buffer, by program order), else memory
  ("mfence",)               blocks until own buffer and NT pool are empty
  ("sfence",)               blocks until own NT pool is empty (store-store fence)
  ("xchg", reg, var, val)   locked RMW: needs empty buffer + pool, atomic on memory
  ("lockadd", var, val)     locked add, same rules (used as a full fence)
allowed_outcomes() returns every final observation reachable.
"""


def allowed_outcomes(threads, observe, init_mem=None):
    """threads: list of op lists. observe: list of ("reg", tid, reg) / ("mem", var).
    Returns a set of tuples (one value per observe entry)."""
    variables = sorted({op[1] if op[0] in ("st", "nt", "lockadd") else op[2]
                        for th in threads for op in th if op[0] not in ("mfence", "sfence")})
    mem0 = tuple((init_mem or {}).get(v, 0) for v in variables)
    vidx = {v: i for i, v in enumerate(variables)}
    n = len(threads)
    start = (tuple([0] * n), tuple(() for _ in range(n)), tuple(() for _ in range(n)),
             tuple(() for _ in range(n)), mem0)
    # state: pcs, regs (tuple of (reg,val) per thread), sbuf (tuple of (var,val,seq)),
    #        ntpool (tuple of (var,val,seq)), mem
    seen = set()
    stack = [start]
    outcomes = set()
    while stack:
        s = stack.pop()
        if s in seen:
            continue
        seen.add(s)
        pcs, regs, sbufs, nts, mem = s
        done = all(pcs[t] == len(threads[t]) for t in range(n)) and \
            all(not sbufs[t] and not nts[t] for t in range(n))
        if done:
            out = []
            for o in observe:
                if o[0] == "reg":
                    out.append(dict(regs[o[1]]).get(o[2], 0))
                else:
                    out.append(mem[vidx[o[1]]])
            outcomes.add(tuple(out))
            continue
        for t in range(n):
            # drain oldest buffered store
            if sbufs[t]:
                var, val, _ = sbufs[t][0]
                m = list(mem)
                m[vidx[var]] = val
                nb = list(sbufs)
                nb[t] = sbufs[t][1:]
                stack.append((pcs, regs, tuple(nb), nts, tuple(m)))
            # drain any NT store
            for k, (var, val, _) in enumerate(nts[t]):
                m = list(mem)
                m[vidx[var]] = val
                np_ = list(nts)
                np_[t] = nts[t][:k] + nts[t][k + 1:]
                stack.append((pcs, regs, sbufs, tuple(np_), tuple(m)))
            if pcs[t] == len(threads[t]):
                continue
            op = threads[t][pcs[t]]
            seq = pcs[t]
            npcs = list(pcs)
            npcs[t] += 1
            npcs = tuple(npcs)
            kind = op[0]
            if kind == "st":
                nb = list(sbufs)
                nb[t] = sbufs[t] + ((op[1], op[2], seq),)
                stack.append((npcs, regs, tuple(nb), nts, mem))
            elif kind == "nt":
                np_ = list(nts)
                np_[t] = nts[t] + ((op[1], op[2], seq),)
                stack.append((npcs, regs, sbufs, tuple(np_), mem))
            elif kind == "ld":
                reg, var = op[1], op[2]
                pend = [e for e in sbufs[t] + nts[t] if e[0] == var]
                val = max(pend, key=lambda e: e[2])[1] if pend else mem[vidx[var]]
                nr = list(regs)
                nr[t] = tuple((r, v) for r, v in regs[t] if r != reg) + ((reg, val),)
                stack.append((npcs, tuple(nr), sbufs, nts, mem))
            elif kind == "mfence":
                if not sbufs[t] and not nts[t]:
                    stack.append((npcs, regs, sbufs, nts, mem))
            elif kind == "sfence":
                if not nts[t]:
                    stack.append((npcs, regs, sbufs, nts, mem))
            elif kind in ("xchg", "lockadd"):
                if sbufs[t] or nts[t]:
                    continue
                var = op[2] if kind == "xchg" else op[1]
                old = mem[vidx[var]]
                m = list(mem)
                nr = regs
                if kind == "xchg":
                    m[vidx[var]] = op[3]
                    nr = list(regs)
                    nr[t] = tuple((r, v) for r, v in regs[t] if r != op[1]) + ((op[1], old),)
                    nr = tuple(nr)
                else:
                    m[vidx[var]] = old + op[2]
                stack.append((npcs, nr, sbufs, nts, tuple(m)))
            else:
                raise ValueError(op)
    return outcomes


def all_combinations(threads, observe):
    """Every outcome a 'no ordering at all' machine could show (for reporting)."""
    import itertools
    vals = {}
    for th in threads:
        for op in th:
            if op[0] in ("st", "nt"):
                vals.setdefault(op[1], {0}).add(op[2])
            if op[0] == "xchg":
                vals.setdefault(op[2], {0}).add(op[3])
    dom = []
    for o in observe:
        if o[0] == "reg":
            var = [op for op in threads[o[1]] if op[0] in ("ld", "xchg") and op[1] == o[2]][0][2]
            dom.append(sorted(vals.get(var, {0})))
        else:
            dom.append(sorted(vals.get(o[1], {0})))
    return set(itertools.product(*dom))
