// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! Closest-point BVH over a triangle mesh (the role of AABBMesh / AABBTreeIndirect). f64 queries over the f32 mesh,
//! median split on the longest axis, up to 4 triangles per leaf; nearer child first, deterministic.
use crate::vec::{fd, V3};
use rayon::prelude::*;
use std::sync::atomic::{AtomicU8, Ordering};

/// Diagnostics (PSW_BVH_TIES): how equal squared distances pick the face. 0 = the first found (the default, like
/// AABBTreeIndirect's strict `<`), 1 = the lowest face index, 2 = the highest. 1 and 2 are order independent.
pub static TIE_MODE: AtomicU8 = AtomicU8::new(0);

#[derive(Clone, Copy)]
struct Node {
    lo: V3,
    hi: V3,
    // leaf: count > 0, first = start in `order`; inner: count == 0, first = left child (right = first + 1)
    first: u32,
    count: u32,
}

pub struct Bvh {
    nodes: Vec<Node>,
    tris: Vec<[V3; 3]>, // in leaf order
    ids: Vec<u32>,      // leaf order -> face index
}

#[inline]
fn box_d2(lo: V3, hi: V3, p: V3) -> f64 {
    let dx = (lo.x - p.x).max(0.).max(p.x - hi.x);
    let dy = (lo.y - p.y).max(0.).max(p.y - hi.y);
    let dz = (lo.z - p.z).max(0.).max(p.z - hi.z);
    dx * dx + dy * dy + dz * dz
}

/// AABBTreeIndirect::closest_point_to_triangle (Ericson), in f64.
#[inline]
pub fn closest_point_on_triangle(p: V3, a: V3, b: V3, c: V3) -> V3 {
    let ab = b - a;
    let ac = c - a;
    let ap = p - a;
    let d1 = ab.dot(ap);
    let d2 = ac.dot(ap);
    if d1 <= 0. && d2 <= 0. {
        return a;
    }
    let bp = p - b;
    let d3 = ab.dot(bp);
    let d4 = ac.dot(bp);
    if d3 >= 0. && d4 <= d3 {
        return b;
    }
    let vc = d1 * d4 - d3 * d2;
    if a != b && vc <= 0. && d1 >= 0. && d3 <= 0. {
        let v = d1 / (d1 - d3);
        return a + v * ab;
    }
    let cp = p - c;
    let d5 = ab.dot(cp);
    let d6 = ac.dot(cp);
    if d6 >= 0. && d5 <= d6 {
        return c;
    }
    let vb = d5 * d2 - d1 * d6;
    if vb <= 0. && d2 >= 0. && d6 <= 0. {
        let w = d2 / (d2 - d6);
        return a + w * ac;
    }
    let va = d3 * d6 - d5 * d4;
    if va <= 0. && (d4 - d3) >= 0. && (d5 - d6) >= 0. {
        let w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return b + w * (c - b);
    }
    let denom = 1.0 / (va + vb + vc);
    let v = vb * denom;
    let w = vc * denom;
    a + ab * v + ac * w
}

impl Bvh {
    pub fn new(verts: &[[f32; 3]], faces: &[[u32; 3]]) -> Bvh {
        let n = faces.len();
        let tri: Vec<[V3; 3]> =
            faces.par_iter().map(|t| [fd(verts[t[0] as usize]), fd(verts[t[1] as usize]), fd(verts[t[2] as usize])]).collect();
        let cen: Vec<V3> = tri.par_iter().map(|t| (t[0] + t[1] + t[2]) / 3.).collect();
        let mut order: Vec<u32> = (0..n as u32).collect();
        let mut nodes: Vec<Node> = Vec::with_capacity(2 * (n / 4 + 1));
        nodes.push(Node { lo: V3::ZERO, hi: V3::ZERO, first: 0, count: 0 });
        // (node, start, end) work list; children are allocated in pairs.
        let mut work = vec![(0usize, 0usize, n)];
        while let Some((ni, s, e)) = work.pop() {
            let mut lo = V3::splat(f64::MAX);
            let mut hi = V3::splat(-f64::MAX);
            let mut clo = V3::splat(f64::MAX);
            let mut chi = V3::splat(-f64::MAX);
            for &f in &order[s..e] {
                let t = &tri[f as usize];
                for q in t {
                    lo = lo.min(*q);
                    hi = hi.max(*q);
                }
                clo = clo.min(cen[f as usize]);
                chi = chi.max(cen[f as usize]);
            }
            nodes[ni].lo = lo;
            nodes[ni].hi = hi;
            if e - s <= 4 {
                nodes[ni].first = s as u32;
                nodes[ni].count = (e - s) as u32;
                continue;
            }
            let ext = chi - clo;
            let axis = if ext.x >= ext.y && ext.x >= ext.z {
                0
            } else if ext.y >= ext.z {
                1
            } else {
                2
            };
            let mid = s + (e - s) / 2;
            order[s..e].select_nth_unstable_by(mid - s, |a, b| {
                let ca = cen[*a as usize].get(axis);
                let cb = cen[*b as usize].get(axis);
                ca.partial_cmp(&cb).unwrap_or(std::cmp::Ordering::Equal).then(a.cmp(b))
            });
            let l = nodes.len();
            nodes.push(Node { lo: V3::ZERO, hi: V3::ZERO, first: 0, count: 0 });
            nodes.push(Node { lo: V3::ZERO, hi: V3::ZERO, first: 0, count: 0 });
            nodes[ni].first = l as u32;
            nodes[ni].count = 0;
            work.push((l + 1, mid, e));
            work.push((l, s, mid));
        }
        let tris = order.iter().map(|&f| tri[f as usize]).collect();
        Bvh { nodes, tris, ids: order }
    }

    pub fn is_empty(&self) -> bool {
        self.ids.is_empty()
    }

    /// Squared distance, the closest face and the closest point (face -1 when empty).
    pub fn closest(&self, p: V3) -> (f64, i32, V3) {
        let mut best = f64::INFINITY;
        let mut bf: i32 = -1;
        let mut bc = V3::ZERO;
        if self.ids.is_empty() {
            return (best, bf, bc);
        }
        let tie = TIE_MODE.load(Ordering::Relaxed);
        let mut stack: [u32; 96] = [0; 96];
        let mut sp = 1usize;
        stack[0] = 0;
        while sp > 0 {
            sp -= 1;
            let node = &self.nodes[stack[sp] as usize];
            let bd = box_d2(node.lo, node.hi, p);
            if bd > best || (bd == best && tie == 0) {
                continue;
            }
            if node.count > 0 {
                let s = node.first as usize;
                for i in s..s + node.count as usize {
                    let t = &self.tris[i];
                    let c = closest_point_on_triangle(p, t[0], t[1], t[2]);
                    let d2 = (p - c).norm2();
                    let id = self.ids[i] as i32;
                    if d2 < best || (d2 == best && ((tie == 1 && id < bf) || (tie == 2 && id > bf))) {
                        best = d2;
                        bf = self.ids[i] as i32;
                        bc = c;
                    }
                }
            } else {
                let l = node.first as usize;
                let dl = box_d2(self.nodes[l].lo, self.nodes[l].hi, p);
                let dr = box_d2(self.nodes[l + 1].lo, self.nodes[l + 1].hi, p);
                // Push the farther first so the nearer is popped first.
                if dl <= dr {
                    if dr < best || (tie != 0 && dr == best) {
                        stack[sp] = (l + 1) as u32;
                        sp += 1;
                    }
                    if dl < best || (tie != 0 && dl == best) {
                        stack[sp] = l as u32;
                        sp += 1;
                    }
                } else {
                    if dl < best || (tie != 0 && dl == best) {
                        stack[sp] = l as u32;
                        sp += 1;
                    }
                    if dr < best || (tie != 0 && dr == best) {
                        stack[sp] = (l + 1) as u32;
                        sp += 1;
                    }
                }
            }
        }
        (best, bf, bc)
    }

    #[inline]
    pub fn sq_dist(&self, p: V3) -> f64 {
        self.closest(p).0
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn closest_matches_brute_force() {
        // A ring of 200 random-ish triangles.
        let mut v = Vec::new();
        let mut f = Vec::new();
        let mut s: u64 = 12345;
        let mut rnd = || {
            s = s.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            ((s >> 33) as f64 / (1u64 << 31) as f64) * 20. - 10.
        };
        for i in 0..200u32 {
            for _ in 0..3 {
                v.push([rnd() as f32, rnd() as f32, rnd() as f32]);
            }
            f.push([3 * i, 3 * i + 1, 3 * i + 2]);
        }
        let b = Bvh::new(&v, &f);
        for _ in 0..500 {
            let p = crate::vec::v3(rnd() * 1.5, rnd() * 1.5, rnd() * 1.5);
            let (d2, _, _) = b.closest(p);
            let mut best = f64::INFINITY;
            for t in &f {
                let c = closest_point_on_triangle(p, fd(v[t[0] as usize]), fd(v[t[1] as usize]), fd(v[t[2] as usize]));
                best = best.min((p - c).norm2());
            }
            assert!((d2 - best).abs() <= 1e-12 * (1. + best));
        }
    }
}
