"""Small deterministic interpreter workloads; these do not claim pyperformance coverage."""
import sys

kind, scale = sys.argv[1:]
n = 4096 if scale == "smoke" else 262144
mask = (1 << 64) - 1
if kind == "dict":
    # String allocations/hashes, insert/replace/read, and deletion of half the keys.
    d = {f"prefix:{i:08x}": (i*37)^54321 for i in range(n)}
    total = 0
    for i in range(2*n):
        k=f"prefix:{(i*65537+11) % n:08x}"
        v=d[k]
        total=(total*257 + v) & mask
        d[k] = (v+13) ^ (i&63)
    for i in range(0,n,2): del d[f"prefix:{i:08x}"]
    print(kind,n,len(d),total,sum(d.values()))
elif kind == "graph":
    # Breadth-first traversal of a deterministic directed graph, all nodes reachable.
    edges=[((i+1)%n,(i*5+13)%n,(i^257)%n) for i in range(n)]
    seen=bytearray(n); seen[0]=1; q=[0]; total=0
    for node in q:
        total=(total*257 + node) & mask
        for other in edges[node]:
            if not seen[other]:
                seen[other]=1; q.append(other)
    print(kind,n,len(q),total)
else:
    raise SystemExit("unknown case")
