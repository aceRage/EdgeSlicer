// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! A port of paint_split_repair (src/libslic3r/PaintSplit.cpp), step for step:
//! 1. a mesh closed by its own indices (every undirected edge used twice, no face repeating an index) comes back
//!    unchanged: a body an earlier split exported keeps the float duplicates Manifold held apart, and welding them
//!    would pinch it;
//! 2. else exact duplicates are merged (its_merge_vertices: to the lowest index, face order kept) and the test repeats;
//! 3. else a tolerance weld (max(1e-5, 1e-7 x the box diagonal), first match in the 27 cells), the faces it collapses
//!    are dropped, every boundary loop is closed with a fan round its centroid, and unused vertices are compacted.
//! `ok` is false when an edge is still not used exactly twice.
use crate::vec::Mesh;
use serde::Serialize;
use std::collections::{BTreeMap, HashMap, VecDeque};

#[derive(Clone, Debug, Default, Serialize)]
pub struct RepairStats {
    pub needed: bool,
    pub ok: bool,
    pub welded: usize,
    pub degenerate_removed: usize,
    pub holes_filled: usize,
    pub faces_added: usize,
    pub nonmanifold_edges: usize,
}

#[inline]
fn ekey(a: u32, b: u32) -> u64 {
    let (a, b) = if a > b { (b, a) } else { (a, b) };
    ((a as u64) << 32) | b as u64
}

fn degenerate(t: &[u32; 3]) -> bool {
    t[0] == t[1] || t[1] == t[2] || t[2] == t[0]
}

fn edge_use(m: &Mesh) -> HashMap<u64, u32> {
    let mut use_: HashMap<u64, u32> = HashMap::with_capacity(m.t.len() * 2);
    for t in &m.t {
        for i in 0..3 {
            *use_.entry(ekey(t[i], t[(i + 1) % 3])).or_insert(0) += 1;
        }
    }
    use_
}

/// Closed by its indices: no degenerate face and every undirected edge used exactly twice.
pub fn closed_by_indices(m: &Mesh) -> bool {
    !m.t.iter().any(degenerate) && edge_use(m).values().all(|&n| n == 2)
}

/// its_merge_vertices: exact duplicates map to the one with the lowest index; the kept vertices keep their order.
fn merge_vertices(m: &mut Mesh) {
    let n = m.v.len();
    let mut sorted: Vec<usize> = (0..n).collect();
    let v = &m.v;
    sorted.sort_by(|&a, &b| {
        let (l, r) = (v[a], v[b]);
        let c = |x: f32, y: f32| x.partial_cmp(&y).unwrap_or(std::cmp::Ordering::Equal);
        c(l[0], r[0]).then(c(l[1], r[1])).then(c(l[2], r[2])).then(a.cmp(&b))
    });
    let mut map: Vec<i64> = vec![-1; n];
    let mut i = 0;
    while i < sorted.len() {
        let u = sorted[i];
        let p = m.v[u];
        let mut j = i + 1;
        while j < sorted.len() {
            let w = sorted[j];
            if m.v[w] != p {
                break;
            }
            map[w] = u as i64;
            j += 1;
        }
        i = j;
    }
    let mut k = 0usize;
    for i in 0..n {
        if map[i] == -1 {
            map[i] = k as i64;
            if k < i {
                m.v[k] = m.v[i];
            }
            k += 1;
        } else {
            map[i] = map[map[i] as usize];
        }
    }
    if k < n {
        m.v.truncate(k);
        for t in &mut m.t {
            for c in t.iter_mut() {
                *c = map[*c as usize] as u32;
            }
        }
    }
}

fn compactify(m: &mut Mesh) {
    let mut map = vec![u32::MAX; m.v.len()];
    for t in &m.t {
        for &c in t {
            map[c as usize] = 0;
        }
    }
    let mut last = 0usize;
    for i in 0..map.len() {
        if map[i] == 0 {
            if last < i {
                m.v[last] = m.v[i];
            }
            map[i] = last as u32;
            last += 1;
        }
    }
    if last < m.v.len() {
        m.v.truncate(last);
        for t in &mut m.t {
            for c in t.iter_mut() {
                *c = map[*c as usize];
            }
        }
    }
}

/// Returns the repaired mesh (None when the input is already closed by its indices: use it as it is) and the stats.
pub fn repair(input: &Mesh) -> (Option<Mesh>, RepairStats) {
    let mut st = RepairStats { ok: true, ..Default::default() };
    if closed_by_indices(input) {
        return (None, st);
    }
    let mut out = input.clone();
    merge_vertices(&mut out);
    if closed_by_indices(&out) {
        return (Some(out), st);
    }
    st.needed = true;

    // 1. Tolerance weld.
    let (mut lo, mut hi) = ([f64::MAX; 3], [-f64::MAX; 3]);
    for p in &out.v {
        for a in 0..3 {
            lo[a] = lo[a].min(p[a] as f64);
            hi[a] = hi[a].max(p[a] as f64);
        }
    }
    let diag = if out.v.is_empty() { 0. } else { ((hi[0] - lo[0]).powi(2) + (hi[1] - lo[1]).powi(2) + (hi[2] - lo[2]).powi(2)).sqrt() };
    let tol = 1e-5f64.max(1e-7 * diag);
    {
        let mut grid: HashMap<[i64; 3], Vec<usize>> = HashMap::new();
        let mut remap = vec![0u32; out.v.len()];
        let d = |a: [f32; 3], b: [f32; 3]| {
            let (x, y, z) = (a[0] as f64 - b[0] as f64, a[1] as f64 - b[1] as f64, a[2] as f64 - b[2] as f64);
            (x * x + y * y + z * z).sqrt()
        };
        for v in 0..out.v.len() {
            let p = out.v[v];
            let c = [(p[0] as f64 / tol).floor() as i64, (p[1] as f64 / tol).floor() as i64, (p[2] as f64 / tol).floor() as i64];
            let mut rep: Option<usize> = None;
            'cells: for dx in -1..=1 {
                for dy in -1..=1 {
                    for dz in -1..=1 {
                        if let Some(cell) = grid.get(&[c[0] + dx, c[1] + dy, c[2] + dz]) {
                            for &w in cell {
                                if d(out.v[w], p) <= tol {
                                    rep = Some(w);
                                    break 'cells;
                                }
                            }
                        }
                    }
                }
            }
            match rep {
                None => {
                    grid.entry(c).or_default().push(v);
                    remap[v] = v as u32;
                }
                Some(w) => {
                    st.welded += 1;
                    remap[v] = w as u32;
                }
            }
        }
        for t in &mut out.t {
            for c in t.iter_mut() {
                *c = remap[*c as usize];
            }
        }
    }

    // 2. Drop the faces the weld collapsed; the others keep their order.
    let before = out.t.len();
    out.t.retain(|t| !degenerate(t));
    st.degenerate_removed = before - out.t.len();

    // 3. Close every boundary loop with a fan.
    {
        let use_ = edge_use(&out);
        let mut from: BTreeMap<u32, VecDeque<u32>> = BTreeMap::new();
        for t in &out.t {
            for i in 0..3 {
                let (a, b) = (t[i], t[(i + 1) % 3]);
                if use_[&ekey(a, b)] == 1 {
                    from.entry(a).or_default().push_back(b);
                }
            }
        }
        let take = |from: &mut BTreeMap<u32, VecDeque<u32>>, a: u32| -> Option<u32> {
            let q = from.get_mut(&a)?;
            let b = q.pop_front();
            if q.is_empty() {
                from.remove(&a);
            }
            b
        };
        let mut added: Vec<[u32; 3]> = Vec::new();
        let mut fill = |loop_: &[u32], out: &mut Mesh, st: &mut RepairStats| {
            let k = loop_.len();
            if k < 3 {
                st.ok = false;
                return;
            }
            if k == 3 {
                added.push([loop_[1], loop_[0], loop_[2]]);
                st.faces_added += 1;
            } else {
                let mut c = [0f64; 3];
                for &v in loop_ {
                    for a in 0..3 {
                        c[a] += out.v[v as usize][a] as f64;
                    }
                }
                let ci = out.v.len() as u32;
                out.v.push([(c[0] / k as f64) as f32, (c[1] / k as f64) as f32, (c[2] / k as f64) as f32]);
                for i in 0..k {
                    added.push([loop_[(i + 1) % k], loop_[i], ci]);
                }
                st.faces_added += k;
            }
            st.holes_filled += 1;
        };
        let guard_max = 2 * out.t.len() + 8;
        while let Some((&first, _)) = from.iter().next() {
            let mut path: Vec<u32> = Vec::new();
            let mut pos: HashMap<u32, usize> = HashMap::new();
            let mut cur = first;
            let mut guard = 0;
            while guard <= guard_max {
                guard += 1;
                let Some(next) = take(&mut from, cur) else {
                    st.ok = false;
                    break;
                };
                pos.insert(cur, path.len());
                path.push(cur);
                match pos.get(&next) {
                    None => {
                        cur = next;
                        continue;
                    }
                    Some(&j) => {
                        fill(&path[j..], &mut out, &mut st);
                        for q in j..path.len() {
                            pos.remove(&path[q]);
                        }
                        path.truncate(j);
                        if path.is_empty() {
                            break;
                        }
                        cur = next;
                    }
                }
            }
        }
        out.t.extend(added);
    }
    compactify(&mut out);
    for (_, n) in edge_use(&out) {
        if n != 2 {
            st.ok = false;
            if n > 2 {
                st.nonmanifold_edges += 1;
            }
        }
    }
    (Some(out), st)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::field::uv_sphere;

    #[test]
    fn closed_mesh_is_kept() {
        let m = uv_sphere(5., 16, 8);
        let (r, st) = repair(&m);
        assert!(r.is_none() && !st.needed && st.ok);
    }

    #[test]
    fn hole_is_filled() {
        let mut m = uv_sphere(5., 16, 8);
        let v0 = m.volume();
        m.t.remove(20);
        m.t.remove(40);
        let (r, st) = repair(&m);
        let r = r.unwrap();
        assert!(st.needed && st.ok, "{st:?}");
        assert_eq!(st.holes_filled, 2);
        assert!(closed_by_indices(&r));
        assert!((r.volume() - v0).abs() < 0.05 * v0);
    }

    #[test]
    fn float_duplicates_are_welded() {
        let m = uv_sphere(5., 16, 8);
        // Unshare every vertex, a few 1e-7 apart: an STL-like soup.
        let mut soup = Mesh::default();
        for t in &m.t {
            let mut nt = [0u32; 3];
            for k in 0..3 {
                let p = m.v[t[k] as usize];
                nt[k] = soup.v.len() as u32;
                soup.v.push([p[0] + 1e-7 * (k as f32), p[1], p[2]]);
            }
            soup.t.push(nt);
        }
        let (r, st) = repair(&soup);
        let r = r.unwrap();
        assert!(st.ok, "{st:?}");
        assert!(closed_by_indices(&r));
        assert_eq!(r.t.len(), m.t.len());
    }
}
