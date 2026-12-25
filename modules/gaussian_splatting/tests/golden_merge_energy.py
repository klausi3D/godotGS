# An independent Python prototype of the energy merge (ADR 6.3 as changed by #1741), written from the rule, for the
# "sat merge matches the ADR prototype" golden table in test_gaussian_splat_hlod.h (kHlodMergeGolden and the m0 checks).
# python golden_merge_energy.py prints the table; --old applies the previous rule (alpha = 1 - exp(-M / C), k <= 1.25)
# and reproduces the table that was committed before #1741, which checks this prototype itself. It regenerates
# hlod_make_fixture(6000, 4000) in float32, buckets on the eps grid and merges each cell:
#   w_i = a_i s_max s_mid; mean and second moment weighted by w; lam = eig(cov), floored at 1e-14;
#   C = 2 pi sqrt(lam1 lam2); E = members' coverage seen along the normal of the two largest axes:
#   M = sum a_i 2 pi sqrt(det P_i), rho = 2 sum_{i<j} a_i a_j int(P_i P_j) / M, E = M (1 - e^-rho) / rho
#   over all pairs (--sampled: the engine's sample above 512 members, see members_coverage in hlod_merge.cpp);
#   k = clamp(sqrt(E / (0.99 C)), 1, 1.5); lam1, lam2 *= k^2; alpha = clamp(E / (C k^2), 0, 0.99).
# Single-member cells and pass-through splats (2 s_max >= eps) are copied unchanged.
import sys

import numpy as np

OLD = "--old" in sys.argv
SAMPLED = "--sampled" in sys.argv

f32 = np.float32


def h(x):
    x &= 0xFFFFFFFF
    x ^= x >> 16
    x = (x * 0x7FEB352D) & 0xFFFFFFFF
    x ^= x >> 15
    x = (x * 0x846CA68B) & 0xFFFFFFFF
    x ^= x >> 16
    return x


def unit(i, k, seed):
    return f32(f32(h(i * 8 + k + seed) >> 8) * f32(1.0 / 16777216.0))


QUATS = [(0, 0, 0, 1), (0.6, 0, 0, 0.8), (0, 0.6, 0, 0.8), (0, 0, 0.6, 0.8), (0.5, 0.5, 0.5, 0.5)]


def fixture(ground, crown):
    P, S, Q, A, DC = [], [], [], [], []
    half = f32(0.5)
    for i in range(ground):
        u = [unit(i, k, 0x1000) for k in range(8)]
        P.append((f32((u[0] - half) * f32(32)), f32((u[1] - half) * f32(0.03125)), f32((u[2] - half) * f32(32))))
        S.append((f32((f32(1) + u[3]) * f32(0.0625)), f32(0.00390625), f32((f32(1) + u[4]) * f32(0.0625))))
        Q.append(QUATS[0])
        A.append(f32(f32(0.25) + u[5] * f32(0.5)))
        DC.append((f32((u[6] - half) * f32(2)), f32((u[7] - half) * f32(2)), f32((u[5] - half) * f32(2))))
    for i in range(crown):
        u = [unit(i, k, 0x2000) for k in range(8)]
        P.append(
            (
                f32(f32(8) + (u[0] - half) * f32(4)),
                f32(f32(3) + (u[1] - half) * f32(4)),
                f32(f32(8) + (u[2] - half) * f32(4)),
            )
        )
        S.append(
            (
                f32((f32(1) + u[3]) * f32(0.015625)),
                f32((f32(1) + u[4]) * f32(0.015625)),
                f32((f32(1) + u[5]) * f32(0.015625)),
            )
        )
        Q.append(QUATS[h(i + 0x3000) % 5])
        A.append(f32(f32(0.25) + u[6] * f32(0.5)))
        DC.append((f32((u[7] - half) * f32(2)), f32((u[3] - half) * f32(2)), f32((u[4] - half) * f32(2))))
    return (
        np.array(P, dtype=np.float32),
        np.array(S, dtype=np.float32),
        np.array(Q, dtype=np.float32),
        np.array(A, dtype=np.float32),
        np.array(DC, dtype=np.float32),
    )


def rotm(q):
    x, y, z, w = (float(v) for v in q)
    n = (x * x + y * y + z * z + w * w) ** 0.5
    x, y, z, w = x / n, y / n, z / n, w / n
    return np.array(
        [
            [1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)],
            [2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)],
            [2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)],
        ]
    )


def sigmas(s):
    a = sorted((abs(float(s[0])), abs(float(s[1])), abs(float(s[2]))), reverse=True)
    return f32(a[0]), f32(a[1])


def mix64(z):
    # splitmix64's finaliser on uint64 arrays, wrapping like the engine's uint64_t
    with np.errstate(over="ignore"):
        z = z + np.uint64(0x9E3779B97F4A7C15)
        z = (z ^ (z >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
        z = (z ^ (z >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
    return z ^ (z >> np.uint64(31))


def position_hash(pos):
    bits = np.ascontiguousarray(np.asarray(pos, dtype=np.float64).astype(np.float32)).view(np.uint32).astype(np.uint64)
    h = mix64(bits[:, 0] | (bits[:, 1] << np.uint64(32)))
    return mix64(h ^ bits[:, 2])


def coverage(cov3, pos, alpha, u, v):
    # Exact over all pairs (the engine samples above 512 members; --sampled mirrors that sample instead).
    n = len(alpha)
    a = np.maximum(np.einsum("i,nij,j->n", u, cov3, u), 1e-14)
    b = np.einsum("i,nij,j->n", u, cov3, v)
    d = np.maximum(np.einsum("i,nij,j->n", v, cov3, v), 1e-14)
    x, y = pos @ u, pos @ v
    al = np.asarray(alpha, dtype=float)
    if SAMPLED:
        # the engine's canonical order: a hash of the position bits, then position x, y, z, then a, d, alpha, b
        order = np.lexsort((b, al, d, a, pos[:, 2], pos[:, 1], pos[:, 0], position_hash(pos)))
        a, b, d, x, y, al = a[order], b[order], d[order], x[order], y[order], al[order]
    det = np.maximum(a * d - b * b, 0)
    mass_all = float(np.sum(al * 2 * np.pi * np.sqrt(det)))
    m = min(n, 512) if SAMPLED else n
    if not mass_all > 0 or m < 2:
        return mass_all
    pick = (np.arange(m, dtype=np.int64) * n) // m
    a, b, d, x, y, al, de = a[pick], b[pick], d[pick], x[pick], y[pick], al[pick], det[pick]
    overlap = 0.0
    for lo in range(0, m, 512):  # rows in blocks: the full m x m arrays need too much memory for large cells
        hi = min(m, lo + 512)
        sa, sb, sd = a[lo:hi, None] + a[None], b[lo:hi, None] + b[None], d[lo:hi, None] + d[None]
        sdet = sa * sd - sb * sb
        dx, dy = x[lo:hi, None] - x[None], y[lo:hi, None] - y[None]
        with np.errstate(divide="ignore", invalid="ignore"):
            q = (sd * dx * dx - 2 * sb * dx * dy + sa * dy * dy) / sdet
            term = (
                al[lo:hi, None] * al[None] * 2 * np.pi * np.sqrt(de[lo:hi, None] * de[None] / sdet) * np.exp(-0.5 * q)
            )
        upper = np.arange(lo, hi)[:, None] < np.arange(m)[None]
        ok = upper & (sdet > 0) & (q <= 60)
        overlap += float(np.sum(term[ok]))
    if m == n:
        rho = 2 * overlap / mass_all
    else:
        mass_sampled = float(np.sum(al * 2 * np.pi * np.sqrt(de)))
        rho = 2 * overlap / mass_sampled * (n - 1) / (m - 1)
    return mass_all * (-np.expm1(-rho)) / rho if rho > 1e-9 else mass_all


def merge(idx, P, S, Q, A, DC):
    if len(idx) == 1:
        i = idx[0]
        return P[i].astype(float), S[i], Q[i], A[i], DC[i], None
    al = np.clip(A[idx].astype(float), 0, 1)
    sm = np.array([sigmas(S[i]) for i in idx], dtype=float)
    w = al * sm[:, 0] * sm[:, 1] + 1e-20
    pos = P[idx].astype(float)
    mean = (w[:, None] * pos).sum(0) / w.sum()
    R = np.array([rotm(Q[i]) for i in idx])
    s2 = S[idx].astype(float) ** 2
    cov3 = np.einsum("nik,nk,njk->nij", R, s2, R)
    dd = pos - mean
    cov = (w[:, None, None] * (cov3 + dd[:, :, None] * dd[:, None, :])).sum(0) / w.sum()
    lam, vec = np.linalg.eigh(cov)
    lam = np.maximum(lam, 1e-14)
    C = 2 * np.pi * np.sqrt(lam[2] * lam[1])
    if OLD:  # the previous rule, to check this prototype against the committed table first
        M = float(np.sum(al * 2 * np.pi * sm[:, 0] * sm[:, 1]))
        k = min(max((M / C) ** 0.5, 1.0), 1.25)
        lam = lam * np.array([1, k * k, k * k])
        alpha = min(1 - np.exp(-M / (C * k * k)), 0.99)
    else:
        E = coverage(cov3, pos, al, vec[:, 2], vec[:, 1])
        k = min(max((E / (C * 0.99)) ** 0.5, 1.0), 1.5)
        lam = lam * np.array([1, k * k, k * k])
        alpha = min(max(E / (C * k * k), 0.0), 0.99)
    dc = (w[:, None] * DC[idx].astype(float)).sum(0) / w.sum()
    scale = np.sqrt(lam).astype(np.float32)
    out_cov = vec @ np.diag(scale.astype(float) ** 2) @ vec.T
    return mean.astype(np.float32).astype(float), scale, None, f32(alpha), dc.astype(np.float32), out_cov


def main():
    P, S, Q, A, DC = fixture(6000, 4000)
    lo, hi = P.min(0), P.max(0)
    extent = float(max(f32(hi[0] - lo[0]), f32(hi[1] - lo[1]), f32(hi[2] - lo[2])))
    for div in (64.0, 16.0, 4.0):
        eps = extent / div
        cells = {}
        outs = []
        for i in range(len(A)):
            smax, _ = sigmas(S[i])
            if 2.0 * float(smax) >= eps:
                outs.append((None, merge([i], P, S, Q, A, DC)))
                continue
            key = tuple(int(np.floor((float(P[i][a]) - float(lo[a])) / eps)) for a in range(3))
            cells.setdefault(key, []).append(i)
        for key in sorted(cells):
            outs.append((key, merge(cells[key], P, S, Q, A, DC)))
        sa = sw = st = 0.0
        wm = np.zeros(3)
        sdc = np.zeros(3)
        for _, (pos, scale, _q, alpha, dc, _c) in outs:
            sc = sorted((abs(f32(scale[0])), abs(f32(scale[1])), abs(f32(scale[2]))), reverse=True)
            wimp = float(f32(f32(min(max(alpha, f32(0)), f32(1))) * sc[0]) * sc[1])
            sa += float(alpha)
            sw += wimp
            st += float(np.sum(np.asarray(scale, dtype=float) ** 2))
            wm += wimp * np.asarray(pos, dtype=float)
            sdc += np.asarray(dc, dtype=float)
        print(
            f"PROTO {int(div)} count {len(outs)} sum_alpha {sa:.10g} sum_w {sw:.10g} wmean {wm[0] / sw:.10g} {wm[1] / sw:.10g} {wm[2] / sw:.10g} "
            f"sum_trace {st:.10g} sum_dc {sdc[0]:.10g} {sdc[1]:.10g} {sdc[2]:.10g}"
        )
        if div == 64.0:
            key, (pos, scale, _q, alpha, dc, c) = outs[0]
            print(
                f"PROTO m0 opacity {float(alpha):.10g} pos {pos[0]:.10g} {pos[1]:.10g} {pos[2]:.10g} dc {dc[0]:.10g} {dc[1]:.10g} {dc[2]:.10g}"
            )
            print("PROTO cov0 " + " ".join(f"{v:.10g}" for v in (c[0, 0], c[0, 1], c[0, 2], c[1, 1], c[1, 2], c[2, 2])))


if __name__ == "__main__":
    main()
