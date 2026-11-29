// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The nearest-skin claim, a line-by-line port of src/libslic3r/PaintSplitField.cpp (R3, engine version 3): the
//! "surely outside" flood grid, the R3 normal-cone gate (facet-normal branch) and tie rule, the coarse-to-fine sparse
//! field (E1) with its closure pass, marching tetrahedra with exact roots (S1), the near-skin refinement (D23) and the
//! pinned Taubin smoothing (S2 / R2). TBB loops are rayon loops; every parallel collect keeps input order, so a run is
//! deterministic (the C++ thread-local concatenation is not).
//!
//! Not ported: the dense OpenVDB path and regional cone normals (cone_normal_mm > 0). Cancel (P1): the coarse-to-fine
//! loop, the closure pass and the refinement rounds stop at their next step once `crate::cancel` is set; the claim then
//! comes back empty, as C++'s does with stats.canceled.
use crate::bvh::Bvh;
use crate::psm::Skin;
use crate::vec::{fd, v3, Mesh, F3, V3};
use rayon::prelude::*;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;

pub struct Region {
    pub surface: Mesh,
    pub facet_comp: Vec<i32>,
    pub area: Vec<f64>,
}

#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct ClaimStats {
    pub voxel: f64,
    pub near_skin_voxel: f64,
    pub complement: bool,
    pub cells: usize,
    pub samples: usize,
    pub queries: usize,
    pub triangles: usize,
    pub simplified: usize,
    pub setup_s: f64,
    pub field_s: f64,
    pub mesh_s: f64,
    pub smooth_s: f64,
    pub closure: usize,
}

pub struct Claim {
    pub mesh: Mesh,
    pub complement: bool,
    pub stats: ClaimStats,
}

pub struct Params {
    pub skin: Skin,
    pub exclude: Vec<i32>,
}

#[inline]
fn fsub(a: F3, b: F3) -> V3 {
    v3((a[0] - b[0]) as f64, (a[1] - b[1]) as f64, (a[2] - b[2]) as f64)
}

/// The f32 cross product of a triangle's edges (Vec3f arithmetic, as its_unnormalized_normal does it).
#[inline]
fn fcross(m: &Mesh, f: usize) -> F3 {
    let t = m.t[f];
    let a = m.v[t[0] as usize];
    let b = m.v[t[1] as usize];
    let c = m.v[t[2] as usize];
    let e1 = [b[0] - a[0], b[1] - a[1], b[2] - a[2]];
    let e2 = [c[0] - a[0], c[1] - a[1], c[2] - a[2]];
    [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
}

/// AABBMesh::normal_by_face_id: the f32 unnormalised normal, cast, normalised in f64.
#[inline]
fn face_normal(m: &Mesh, f: usize) -> V3 {
    fd(fcross(m, f)).normalized()
}

#[inline]
fn ekey(a: u32, b: u32) -> u64 {
    let (a, b) = if a > b { (b, a) } else { (a, b) };
    ((a as u64) << 32) | b as u64
}

// ------------------------------------------------------------------------------------------------- inside / outside

/// PaintSplitOutside: a coarse grid over the part's box flooded from its border through the cells the skin misses.
pub struct Outside {
    c: f64,
    o: V3,
    n: [i32; 3],
    flood: Vec<u8>,
}

impl Outside {
    pub fn new(mesh: &Mesh, tree: &Bvh, margin: f64) -> Outside {
        let (lo, hi) = mesh.bbox();
        let size = (hi - lo) + V3::splat(2. * margin);
        let c = 1.5f64.max((1f64.max(size.x * size.y * size.z) / 600000.).cbrt());
        let o = lo - V3::splat(margin + c);
        let mut n = [0i32; 3];
        for a in 0..3 {
            n[a] = ((size.get(a) + 2. * c) / c).ceil() as i32 + 1;
        }
        let (nx, ny, nz) = (n[0] as usize, n[1] as usize, n[2] as usize);
        let total = nx * ny * nz;
        let lim = 0.5 * 3f64.sqrt() * c * 1.01 + 1e-6;
        let mut barrier = vec![0u8; total];
        barrier.par_chunks_mut(nx * ny).enumerate().for_each(|(k, slab)| {
            for j in 0..ny {
                for i in 0..nx {
                    let p = o + c * v3(i as f64 + 0.5, j as f64 + 0.5, k as f64 + 0.5);
                    slab[j * nx + i] = (tree.sq_dist(p) <= lim * lim) as u8;
                }
            }
        });
        let _ = nz;
        let mut flood = vec![0u8; total];
        let mut queue: Vec<usize> = Vec::new();
        let idx = |i: i32, j: i32, k: i32| (k as usize * ny + j as usize) * nx + i as usize;
        let push = |i: i32, j: i32, k: i32, flood: &mut Vec<u8>, queue: &mut Vec<usize>| {
            if i < 0 || j < 0 || k < 0 || i >= n[0] || j >= n[1] || k >= n[2] {
                return;
            }
            let c = idx(i, j, k);
            if barrier[c] != 0 || flood[c] != 0 {
                return;
            }
            flood[c] = 1;
            queue.push(c);
        };
        for k in 0..n[2] {
            for j in 0..n[1] {
                for i in 0..n[0] {
                    if i == 0 || j == 0 || k == 0 || i == n[0] - 1 || j == n[1] - 1 || k == n[2] - 1 {
                        push(i, j, k, &mut flood, &mut queue);
                    }
                }
            }
        }
        let mut q = 0;
        while q < queue.len() {
            let c = queue[q];
            q += 1;
            let i = (c % nx) as i32;
            let j = ((c / nx) % ny) as i32;
            let k = (c / (nx * ny)) as i32;
            push(i - 1, j, k, &mut flood, &mut queue);
            push(i + 1, j, k, &mut flood, &mut queue);
            push(i, j - 1, k, &mut flood, &mut queue);
            push(i, j + 1, k, &mut flood, &mut queue);
            push(i, j, k - 1, &mut flood, &mut queue);
            push(i, j, k + 1, &mut flood, &mut queue);
        }
        Outside { c, o, n, flood }
    }

    #[inline]
    pub fn flooded(&self, p: V3) -> bool {
        let q = (p - self.o) / self.c;
        let (i, j, k) = (q.x.floor() as i32, q.y.floor() as i32, q.z.floor() as i32);
        if i < 0 || j < 0 || k < 0 || i >= self.n[0] || j >= self.n[1] || k >= self.n[2] {
            return true;
        }
        self.flood[(k as usize * self.n[1] as usize + j as usize) * self.n[0] as usize + i as usize] != 0
    }
}

/// PaintSplitPart: the closed part, its BVH and the flood grids (one per margin), shared by the claims of a pass.
pub struct PreparedPart<'a> {
    pub mesh: &'a Mesh,
    pub tree: &'a Bvh,
    pub outside: Mutex<Vec<(f64, Arc<Outside>)>>,
}

impl<'a> PreparedPart<'a> {
    fn outside(&self, margin: f64) -> Arc<Outside> {
        let mut g = self.outside.lock().unwrap();
        for (m, o) in g.iter() {
            if *m == margin {
                return o.clone();
            }
        }
        let o = Arc::new(Outside::new(self.mesh, self.tree, margin));
        g.push((margin, o.clone()));
        o
    }
}

// ------------------------------------------------------------------------------------------------- R3: the cone gate

struct Cone {
    on: bool,
    cos_t: f64,
    ramp: f64,
    fnorm: Vec<V3>,     // per S facet
    edge_line: Vec<u8>, // per S facet x 3
    vert_line: Vec<u8>, // per surface vertex
    vstart: Vec<u32>,
    vfaces: Vec<u32>,
}

impl Cone {
    fn new(region: &Region, s: &Mesh, comp: i32, p: &Params, h0: f64) -> Cone {
        let on = p.skin.cone_deg < 180. - 1e-9;
        let mut cone =
            Cone { on, cos_t: -1., ramp: 0., fnorm: vec![], edge_line: vec![], vert_line: vec![], vstart: vec![], vfaces: vec![] };
        if !on {
            return cone;
        }
        cone.cos_t = (p.skin.cone_deg.clamp(0., 180.) * std::f64::consts::PI / 180.).cos();
        cone.ramp = if p.skin.cone_ramp >= 0. { p.skin.cone_ramp } else { 2. * h0 };
        let nf = s.t.len();
        let nv = s.v.len();
        cone.fnorm = (0..nf)
            .map(|f| {
                let t = s.t[f];
                let n = fsub(s.v[t[1] as usize], s.v[t[0] as usize]).cross(fsub(s.v[t[2] as usize], s.v[t[0] as usize]));
                if n.norm2() > 0. {
                    n.normalized()
                } else {
                    V3::ZERO
                }
            })
            .collect();
        let mut edges: Vec<(u64, u32)> = Vec::with_capacity(3 * nf);
        for f in 0..nf {
            for k in 0..3 {
                edges.push((ekey(s.t[f][k], s.t[f][(k + 1) % 3]), (3 * f + k) as u32));
            }
        }
        edges.par_sort_unstable();
        let mut line_keys: Vec<u64> = Vec::new();
        cone.edge_line = vec![0; 3 * nf];
        let mut i = 0;
        while i < edges.len() {
            let mut e = i;
            while e < edges.len() && edges[e].0 == edges[i].0 {
                e += 1;
            }
            if e - i == 1 {
                cone.edge_line[edges[i].1 as usize] = 1;
                line_keys.push(edges[i].0);
            }
            i = e;
        }
        if !p.exclude.is_empty() && !line_keys.is_empty() {
            let mut excluded: Vec<u64> = Vec::new();
            for f in 0..region.surface.t.len() {
                let c = region.facet_comp[f];
                if c < 0 || c == comp || !p.exclude.contains(&c) {
                    continue;
                }
                let t = region.surface.t[f];
                for k in 0..3 {
                    let key = ekey(t[k], t[(k + 1) % 3]);
                    if line_keys.binary_search(&key).is_ok() {
                        excluded.push(key);
                    }
                }
            }
            excluded.sort_unstable();
            for (key, fk) in &edges {
                if cone.edge_line[*fk as usize] != 0 && excluded.binary_search(key).is_ok() {
                    cone.edge_line[*fk as usize] = 0;
                }
            }
        }
        cone.vert_line = vec![0; nv];
        for f in 0..nf {
            for k in 0..3 {
                if cone.edge_line[3 * f + k] != 0 {
                    cone.vert_line[s.t[f][k] as usize] = 1;
                    cone.vert_line[s.t[f][(k + 1) % 3] as usize] = 1;
                }
            }
        }
        cone.vstart = vec![0; nv + 1];
        for t in &s.t {
            for k in 0..3 {
                cone.vstart[t[k] as usize + 1] += 1;
            }
        }
        for v in 0..nv {
            cone.vstart[v + 1] += cone.vstart[v];
        }
        cone.vfaces = vec![0; cone.vstart[nv] as usize];
        let mut fill: Vec<u32> = cone.vstart[..nv].to_vec();
        for f in 0..nf {
            for k in 0..3 {
                let v = s.t[f][k] as usize;
                cone.vfaces[fill[v] as usize] = f as u32;
                fill[v] += 1;
            }
        }
        cone
    }

    /// The gate term at p (nearest selected point c on S facet f, |p - c| = ds); None when p is not gated.
    #[inline]
    fn term(&self, s: &Mesh, p: V3, f: usize, c: V3, ds: f64) -> Option<f64> {
        let t = s.t[f];
        let d = p - c;
        let eps2 = 1e-8;
        let mut vert: i64 = -1;
        let mut edge: i64 = -1;
        for k in 0..3 {
            if vert >= 0 {
                break;
            }
            if self.vert_line[t[k] as usize] != 0 && (fd(s.v[t[k] as usize]) - c).norm2() < eps2 {
                vert = t[k] as i64;
            }
        }
        if vert < 0 {
            for k in 0..3 {
                if edge >= 0 {
                    break;
                }
                if self.edge_line[3 * f + k] == 0 {
                    continue;
                }
                let a = fd(s.v[t[k] as usize]);
                let b = fd(s.v[t[(k + 1) % 3] as usize]);
                let ab = b - a;
                let sp = if ab.norm2() > 0. { ((c - a).dot(ab) / ab.norm2()).clamp(0., 1.) } else { 0. };
                if (a + sp * ab - c).norm2() < eps2 {
                    edge = k as i64;
                }
            }
        }
        let dot;
        if vert >= 0 {
            let mut m = -f64::MAX;
            for i in self.vstart[vert as usize]..self.vstart[vert as usize + 1] {
                m = m.max(-d.dot(self.fnorm[self.vfaces[i as usize] as usize]));
            }
            dot = m;
        } else if edge >= 0 {
            dot = -d.dot(self.fnorm[f]);
        } else {
            return None;
        }
        Some((self.cos_t * ds - dot).min(dot) - self.ramp)
    }
}

// ------------------------------------------------------------------------------------------------- the field

#[derive(Clone, Copy, Default)]
struct Val {
    g: f64,
    d: f32,
    clip: bool,
}

struct Field<'a> {
    s: &'a Mesh,
    u: &'a Mesh,
    ts: &'a Bvh,
    tu: &'a Bvh,
    te: Option<&'a Bvh>,
    outside: &'a Outside,
    reach: f64,
    depth: f64,
    clip: f64,
    complement: bool,
    box_lo: V3,
    box_hi: V3,
    queries: &'a AtomicUsize,
    cone: Option<&'a Cone>,
}

impl<'a> Field<'a> {
    #[inline]
    fn claim_f(&self, p: V3, ds: f64, fs: i32, cs: V3, du: f64, fu: i32, nq: &mut usize) -> f64 {
        let mut f = (ds - du).max(ds - self.reach);
        if self.depth > 0. {
            f = f.max(ds - self.depth);
        }
        let cone = match self.cone {
            Some(c) if c.on => c,
            _ => return f,
        };
        if (ds - du).abs() <= 1e-9 * (1. + ds) && fu >= 0 {
            if (p - cs).dot(face_normal(self.u, fu as usize)) < 0. {
                return f.max(1e-9);
            }
            f = (-1e-9f64).max(ds - self.reach);
            if self.depth > 0. {
                f = f.max(ds - self.depth);
            }
        }
        if let Some(te) = self.te {
            *nq += 1;
            if te.sq_dist(p) < du * du {
                return f;
            }
        }
        if let Some(k) = cone.term(self.s, p, fs as usize, cs, ds) {
            f = f.max(k);
        }
        f
    }

    #[inline]
    fn box_sdf(&self, p: V3) -> f64 {
        let q = (p - 0.5 * (self.box_lo + self.box_hi)).abs() - 0.5 * (self.box_hi - self.box_lo);
        let out = q.max(V3::ZERO).norm();
        if out > 0. {
            out
        } else {
            0f64.min(q.max_coeff())
        }
    }

    #[inline]
    fn eval(&self, p: V3) -> Val {
        let bx = self.box_sdf(p);
        let (ds2, fs, cs) = self.ts.closest(p);
        let ds = ds2.sqrt();
        let mut nq = 1usize;
        if !self.complement && ds - self.reach > 0. {
            self.queries.fetch_add(nq, Ordering::Relaxed);
            return Val { g: (ds - self.reach).max(bx), d: ds as f32, clip: bx >= ds - self.reach };
        }
        let (du2, fu, _cu) = self.tu.closest(p);
        let du = du2.sqrt();
        nq += 1;
        let f = self.claim_f(p, ds, fs, cs, du, fu, &mut nq);
        let mut v = if self.complement { -f } else { f };
        let d = ds.min(du);
        let mut out = Val { g: 0., d: d as f32, clip: false };
        if d - self.clip > v && self.outside.flooded(p) {
            v = d - self.clip;
            out.clip = true;
        }
        if bx > v {
            v = bx;
            out.clip = true;
        }
        out.g = v;
        self.queries.fetch_add(nq, Ordering::Relaxed);
        out
    }

    /// Illinois regula falsi on a -> b; returns t and the last evaluated distance.
    fn root(&self, a: V3, b: V3, ga: f64, gb: f64, iters: i32) -> (f64, f32) {
        let (mut t0, mut t1, mut f0, mut f1) = (0f64, 1f64, ga, gb);
        let mut side = 0;
        let mut t = f0 / (f0 - f1);
        let mut d = 0f32;
        for _ in 0..iters {
            let v = self.eval(a + t * (b - a));
            d = v.d;
            if v.g == 0. {
                break;
            }
            if (v.g < 0.) == (f0 < 0.) {
                t0 = t;
                f0 = v.g;
                if side == -1 {
                    f1 *= 0.5;
                }
                side = -1;
            } else {
                t1 = t;
                f1 = v.g;
                if side == 1 {
                    f0 *= 0.5;
                }
                side = 1;
            }
            t = (f0 * t1 - f1 * t0) / (f0 - f1);
        }
        (t, d)
    }
}

#[inline]
fn key(i: u32, j: u32, k: u32) -> u64 {
    ((k as u64) << 42) | ((j as u64) << 21) | i as u64
}
#[inline]
fn ki(k: u64) -> u32 {
    (k & 0x1FFFFF) as u32
}
#[inline]
fn kj(k: u64) -> u32 {
    ((k >> 21) & 0x1FFFFF) as u32
}
#[inline]
fn kk(k: u64) -> u32 {
    (k >> 42) as u32
}

fn merge_sorted<T: Copy>(a: &[u64], av: &[T], b: &[u64], bv: &[T]) -> (Vec<u64>, Vec<T>) {
    let mut mk = Vec::with_capacity(a.len() + b.len());
    let mut mv = Vec::with_capacity(a.len() + b.len());
    let (mut x, mut y) = (0, 0);
    while x < a.len() || y < b.len() {
        if y == b.len() || (x < a.len() && a[x] < b[y]) {
            mk.push(a[x]);
            mv.push(av[x]);
            x += 1;
        } else {
            mk.push(b[y]);
            mv.push(bv[y]);
            y += 1;
        }
    }
    (mk, mv)
}

// ------------------------------------------------------------------------------------------------- smoothing

/// ps_taubin: lambda 0.5, mu -0.53, a weight per vertex (0 = pinned), f32 arithmetic.
fn taubin(m: &mut Mesh, weight: &[f32], passes: i32) {
    let nv = m.v.len();
    if passes <= 0 || nv == 0 || weight.len() != nv {
        return;
    }
    let mut pairs: Vec<(u32, u32)> = Vec::with_capacity(m.t.len() * 6);
    for t in &m.t {
        for k in 0..3 {
            pairs.push((t[k], t[(k + 1) % 3]));
            pairs.push((t[(k + 1) % 3], t[k]));
        }
    }
    pairs.par_sort_unstable();
    pairs.dedup();
    let mut start = vec![0u32; nv + 1];
    for p in &pairs {
        start[p.0 as usize + 1] += 1;
    }
    for v in 0..nv {
        start[v + 1] += start[v];
    }
    let nbr: Vec<u32> = pairs.iter().map(|p| p.1).collect();
    drop(pairs);
    let mut next: Vec<F3> = vec![[0.; 3]; nv];
    let mut step = |m: &mut Mesh, factor: f32| {
        let verts = &m.v;
        next.par_iter_mut().enumerate().for_each(|(v, out)| {
            let p = verts[v];
            if weight[v] <= 0. || start[v + 1] == start[v] {
                *out = p;
                return;
            }
            let mut c = [0f32; 3];
            for i in start[v]..start[v + 1] {
                let q = verts[nbr[i as usize] as usize];
                c[0] += q[0];
                c[1] += q[1];
                c[2] += q[2];
            }
            let n = (start[v + 1] - start[v]) as f32;
            c = [c[0] / n, c[1] / n, c[2] / n];
            let s = factor * weight[v];
            *out = [p[0] + s * (c[0] - p[0]), p[1] + s * (c[1] - p[1]), p[2] + s * (c[2] - p[2])];
        });
        std::mem::swap(&mut m.v, &mut next);
    };
    for _ in 0..passes {
        step(m, 0.5);
        step(m, -0.53);
    }
}

// ------------------------------------------------------------------------------------------------- near-skin refinement

fn refine_near_skin(m: &mut Mesh, dist: &mut Vec<f32>, field: &Field, band: f64) {
    let nt = m.t.len();
    let tn: Vec<F3> = (0..nt).into_par_iter().map(|f| fcross(m, f)).collect();
    let mut edges: Vec<(u64, u32)> = Vec::new();
    for f in 0..nt {
        let t = m.t[f];
        for k in 0..3 {
            let (a, b) = (t[k], t[(k + 1) % 3]);
            if (dist[a as usize].min(dist[b as usize]) as f64) < band {
                edges.push((ekey(a, b), f as u32));
            }
        }
    }
    if edges.is_empty() {
        return;
    }
    edges.par_sort_unstable();
    let mut keys: Vec<u64> = Vec::new();
    let mut normal: Vec<F3> = Vec::new();
    let mut i = 0;
    while i < edges.len() {
        let mut e = i;
        let mut n = [0f32; 3];
        while e < edges.len() && edges[e].0 == edges[i].0 {
            let q = tn[edges[e].1 as usize];
            n = [n[0] + q[0], n[1] + q[1], n[2] + q[2]];
            e += 1;
        }
        keys.push(edges[i].0);
        normal.push(n);
        i = e;
    }
    let base = m.v.len();
    let verts = &m.v;
    let dref = &*dist;
    let mids: Vec<(F3, f32)> = keys
        .par_iter()
        .enumerate()
        .map(|(i, &k)| {
            let ia = (k >> 32) as usize;
            let ib = (k & 0xFFFF_FFFF) as usize;
            let a = fd(verts[ia]);
            let b = fd(verts[ib]);
            let mm = 0.5 * (a + b);
            let half = 0.5 * (b - a).norm();
            let mut n = fd(normal[i]);
            let nl = n.norm();
            let mut mid = mm.to_f();
            let mut mid_d = 0.5f32 * (dref[ia] + dref[ib]);
            if nl <= 0. || half <= 0. {
                return (mid, mid_d);
            }
            n = n / nl;
            let v0 = field.eval(mm);
            mid_d = v0.d;
            if v0.g == 0. {
                return (mid, mid_d);
            }
            let q = if v0.g < 0. { mm + half * n } else { mm - half * n };
            let v1 = field.eval(q);
            if (v1.g < 0.) == (v0.g < 0.) {
                return (mid, mid_d);
            }
            let (t, d) = field.root(mm, q, v0.g, v1.g, 4);
            let t = t.clamp(0., 1.);
            mid = (mm + t * (q - mm)).to_f();
            mid_d = d;
            (mid, mid_d)
        })
        .collect();
    for (p, d) in &mids {
        m.v.push(*p);
        dist.push(*d);
    }
    let split_of = |a: u32, b: u32| -> i64 {
        match keys.binary_search(&ekey(a, b)) {
            Ok(i) => (base + i) as i64,
            Err(_) => -1,
        }
    };
    let d2 = |m: &Mesh, x: u32, y: u32| {
        let p = m.v[x as usize];
        let q = m.v[y as usize];
        let e = [p[0] - q[0], p[1] - q[1], p[2] - q[2]];
        e[0] * e[0] + e[1] * e[1] + e[2] * e[2]
    };
    let mut out: Vec<[u32; 3]> = Vec::with_capacity(nt + 3 * keys.len());
    for f in 0..nt {
        let t = m.t[f];
        let mm = [split_of(t[0], t[1]), split_of(t[1], t[2]), split_of(t[2], t[0])];
        let n = mm.iter().filter(|&&x| x >= 0).count();
        if n == 0 {
            out.push(t);
        } else if n == 3 {
            let m3 = [mm[0] as u32, mm[1] as u32, mm[2] as u32];
            out.push([t[0], m3[0], m3[2]]);
            out.push([m3[0], t[1], m3[1]]);
            out.push([m3[2], m3[1], t[2]]);
            out.push([m3[0], m3[1], m3[2]]);
        } else if n == 1 {
            let k = if mm[0] >= 0 {
                0
            } else if mm[1] >= 0 {
                1
            } else {
                2
            };
            let (a, b, c) = (t[k], t[(k + 1) % 3], t[(k + 2) % 3]);
            out.push([a, mm[k] as u32, c]);
            out.push([mm[k] as u32, b, c]);
        } else {
            let k = if mm[0] < 0 {
                0
            } else if mm[1] < 0 {
                1
            } else {
                2
            };
            let (a, b, c) = (t[k], t[(k + 1) % 3], t[(k + 2) % 3]);
            let mb = mm[(k + 1) % 3] as u32;
            let mc = mm[(k + 2) % 3] as u32;
            out.push([mb, c, mc]);
            if d2(m, a, mb) < d2(m, b, mc) {
                out.push([a, b, mb]);
                out.push([a, mb, mc]);
            } else {
                out.push([a, b, mc]);
                out.push([b, mb, mc]);
            }
        }
    }
    m.t = out;
}

// ------------------------------------------------------------------------------------------------- the claim

const KUHN: [[usize; 4]; 6] = [[0, 1, 3, 7], [0, 1, 5, 7], [0, 2, 3, 7], [0, 2, 6, 7], [0, 4, 5, 7], [0, 4, 6, 7]];

#[inline]
fn cp(q: usize) -> V3 {
    v3((q & 1) as f64, ((q >> 1) & 1) as f64, ((q >> 2) & 1) as f64)
}

/// ps_nearest_cutter on a prepared part (the sparse engine).
pub fn nearest_cutter(part: &PreparedPart, region: &Region, comp: i32, params: &Params) -> Claim {
    let mut out = Claim { mesh: Mesh::default(), complement: false, stats: ClaimStats::default() };
    let mesh = part.mesh;
    if comp < 0 || comp as usize >= region.area.len() || mesh.t.is_empty() {
        return out;
    }
    let t0 = Instant::now();
    let mut s = Mesh { v: region.surface.v.clone(), t: vec![] };
    let mut u = Mesh { v: region.surface.v.clone(), t: vec![] };
    let (mut area_s, mut area_u) = (0f64, 0f64);
    for f in 0..region.surface.t.len() {
        let t = region.surface.t[f];
        let n = fcross(&region.surface, f);
        let a = 0.5 * ((n[0] * n[0] + n[1] * n[1] + n[2] * n[2]).sqrt() as f64);
        let c = region.facet_comp[f];
        if c == comp {
            s.t.push(t);
            area_s += a;
        } else if c < 0 || !params.exclude.contains(&c) {
            u.t.push(t);
            area_u += a;
        }
    }
    if s.t.is_empty() || u.t.is_empty() {
        return out;
    }
    let (mut sb_lo, mut sb_hi) = (V3::splat(f64::MAX), V3::splat(-f64::MAX));
    for t in &s.t {
        for k in 0..3 {
            sb_lo = sb_lo.min(fd(s.v[t[k] as usize]));
            sb_hi = sb_hi.max(fd(s.v[t[k] as usize]));
        }
    }
    let (mb_lo, mb_hi) = mesh.bbox();
    let skin = &params.skin;
    let depth = skin.depth.max(0.);
    let reach = if depth > 0. { depth } else { (0.5 * (sb_hi - sb_lo).norm() + 5.).min(0.5 * (mb_hi - mb_lo).norm()) };
    let mut box_lo = (sb_lo - V3::splat(reach + 1.)).max(mb_lo - V3::splat(1.));
    let mut box_hi = (sb_hi + V3::splat(reach + 1.)).min(mb_hi + V3::splat(1.));
    let h0 = if skin.voxel > 0. { skin.voxel } else { 0.6 };
    let (tree_s, tree_u) = rayon::join(|| Bvh::new(&s.v, &s.t), || Bvh::new(&u.v, &u.t));
    let skin_s = skin.skin_smoothing.clamp(0., 1.);
    let margin = (8. * h0).max(1.) + 1.;
    let outside = part.outside(margin);
    let queries = AtomicUsize::new(0);
    let clip = (8. * h0).max(1.);
    let complement = skin.allow_complement && area_s > area_u;
    if complement {
        box_lo = mb_lo - V3::splat(clip + 2. * h0);
        box_hi = mb_hi + V3::splat(clip + 2. * h0);
    }
    let cone = Cone::new(region, &s, comp, params, h0);
    let mut e_mesh = Mesh::default();
    let mut tree_e: Option<Bvh> = None;
    if cone.on && !params.exclude.is_empty() {
        e_mesh.v = region.surface.v.clone();
        for f in 0..region.surface.t.len() {
            let c = region.facet_comp[f];
            if c >= 0 && c != comp && params.exclude.contains(&c) {
                e_mesh.t.push(region.surface.t[f]);
            }
        }
        if !e_mesh.t.is_empty() {
            tree_e = Some(Bvh::new(&e_mesh.v, &e_mesh.t));
        }
    }
    let field = Field {
        s: &s,
        u: &u,
        ts: &tree_s,
        tu: &tree_u,
        te: tree_e.as_ref(),
        outside: &outside,
        reach: reach + h0,
        depth,
        clip,
        complement,
        box_lo,
        box_hi,
        queries: &queries,
        cone: if cone.on { Some(&cone) } else { None },
    };
    out.complement = complement;
    out.stats.complement = complement;
    out.stats.setup_s = t0.elapsed().as_secs_f64();

    // ---- E1: coarse to fine. The top cells are 2^L fine voxels, about 4 mm.
    let t1 = Instant::now();
    let mut l = 0u32;
    while l < 8 && h0 * (1u32 << (l + 1)) as f64 <= 4.5 {
        l += 1;
    }
    let origin = box_lo - V3::splat(h0);
    let span = (box_hi - box_lo) + V3::splat(2. * h0);
    let top = 1u32 << l;
    let mut ntop = [0u32; 3];
    for a in 0..3 {
        ntop[a] = (span.get(a) / (h0 * top as f64)).ceil() as u32 + 1;
    }
    if (0..3).any(|a| ntop[a] as u64 * top as u64 >= (1u64 << 21)) {
        eprintln!("paint split worker: the claim's lattice is too large");
        return out;
    }
    let node_pos = |i: f64, j: f64, k: f64| origin + h0 * v3(i, j, k);
    let mut cells: Vec<u64> = Vec::with_capacity((ntop[0] * ntop[1] * ntop[2]) as usize);
    for k in 0..ntop[2] {
        for j in 0..ntop[1] {
            for i in 0..ntop[0] {
                cells.push(key(i, j, k));
            }
        }
    }
    let mut level = l as i32;
    let mut evaluated = 0usize;
    let mut prev_kept = 0usize;
    loop {
        if crate::cancel::requested() {
            return out;
        }
        let size = (1u32 << level) as f64;
        let lim = 3f64.sqrt() * size * h0 * 1.001 + 1e-9;
        let keep: Vec<bool> = cells
            .par_iter()
            .map(|&c| {
                let p = node_pos((ki(c) as f64 + 0.5) * size, (kj(c) as f64 + 0.5) * size, (kk(c) as f64 + 0.5) * size);
                field.eval(p).g.abs() <= lim
            })
            .collect();
        evaluated += cells.len();
        let mut w = 0;
        for c in 0..cells.len() {
            if keep[c] {
                cells[w] = cells[c];
                w += 1;
            }
        }
        cells.truncate(w);
        if level == 0 {
            break;
        }
        let growth = if prev_kept > 0 { 4f64.max(cells.len() as f64 / prev_kept as f64) } else { 4. };
        if growth * cells.len() as f64 > skin.max_cells.max(1000) as f64 {
            break;
        }
        prev_kept = cells.len();
        cells = cells
            .par_iter()
            .flat_map_iter(|&c| {
                let (i, j, k) = (2 * ki(c), 2 * kj(c), 2 * kk(c));
                (0..8u32).map(move |q| key(i + (q & 1), j + ((q >> 1) & 1), k + ((q >> 2) & 1)))
            })
            .collect();
        level -= 1;
    }
    let step = 1u32 << level;
    let h = h0 * step as f64;
    out.stats.voxel = h;

    // The cells' corners, evaluated once each; then the closure pass.
    cells.par_sort_unstable();
    let corner_key =
        |cell: u64, q: u32| key((ki(cell) + (q & 1)) * step, (kj(cell) + ((q >> 1) & 1)) * step, (kk(cell) + ((q >> 2) & 1)) * step);
    let mut nodes: Vec<u64> = Vec::new();
    let mut nval: Vec<Val> = Vec::new();
    let add_nodes = |new_cells: &[u64], nodes: &mut Vec<u64>, nval: &mut Vec<Val>| {
        let mut add: Vec<u64> = new_cells.par_iter().flat_map_iter(|&c| (0..8u32).map(move |q| corner_key(c, q))).collect();
        add.par_sort_unstable();
        add.dedup();
        let fresh: Vec<u64> = add.into_par_iter().filter(|k| nodes.binary_search(k).is_err()).collect();
        let fv: Vec<Val> = fresh.par_iter().map(|&n| field.eval(node_pos(ki(n) as f64, kj(n) as f64, kk(n) as f64))).collect();
        let (mk, mv) = merge_sorted(nodes, nval, &fresh, &fv);
        *nodes = mk;
        *nval = mv;
    };
    add_nodes(&cells, &mut nodes, &mut nval);
    let mut closure_added = 0usize;
    let mut frontier = cells.clone();
    let mut pass = 0;
    while pass < 100000 && !frontier.is_empty() {
        if crate::cancel::requested() {
            return out;
        }
        pass += 1;
        let nodes_r = &nodes;
        let nval_r = &nval;
        let mut cand: Vec<u64> = frontier
            .par_iter()
            .flat_map_iter(|&cell| {
                let mut found: Vec<u64> = Vec::new();
                let mut inside = [false; 8];
                for q in 0..8u32 {
                    let ck = corner_key(cell, q);
                    let i = nodes_r.partition_point(|&k| k < ck);
                    inside[q as usize] = nval_r[i].g < 0.;
                }
                let ijk = [ki(cell), kj(cell), kk(cell)];
                for axis in 0..3 {
                    for side in 0..2u32 {
                        let mut n_in = 0;
                        for q in 0..8u32 {
                            if (q >> axis) & 1 == side {
                                n_in += inside[q as usize] as i32;
                            }
                        }
                        if n_in == 0 || n_in == 4 {
                            continue;
                        }
                        if side == 0 && ijk[axis] == 0 {
                            continue;
                        }
                        let mut nb = ijk;
                        nb[axis] = if side == 0 { nb[axis] - 1 } else { nb[axis] + 1 };
                        found.push(key(nb[0], nb[1], nb[2]));
                    }
                }
                found.into_iter()
            })
            .collect();
        cand.par_sort_unstable();
        cand.dedup();
        cand.retain(|k| cells.binary_search(k).is_err());
        if cand.is_empty() {
            break;
        }
        add_nodes(&cand, &mut nodes, &mut nval);
        let unit = vec![(); cand.len()];
        let unit_c = vec![(); cells.len()];
        cells = merge_sorted(&cells, &unit_c, &cand, &unit).0;
        closure_added += cand.len();
        frontier = cand;
    }
    out.stats.cells = cells.len();
    out.stats.samples = evaluated + nodes.len();
    out.stats.field_s = t1.elapsed().as_secs_f64();

    // ---- S1: marching tetrahedra (Kuhn split, consistent across cells) with exact roots.
    let t2 = Instant::now();
    let node_of = |k: u64| nodes.partition_point(|&x| x < k) as u32;
    let tris: Vec<[u64; 3]> = cells
        .par_iter()
        .flat_map_iter(|&cell| {
            let mut tris: Vec<[u64; 3]> = Vec::new();
            let (i, j, k) = (ki(cell) * step, kj(cell) * step, kk(cell) * step);
            let mut cn = [0u32; 8];
            let mut inside = [false; 8];
            let mut nin = 0;
            for q in 0..8u32 {
                cn[q as usize] = node_of(key(i + (q & 1) * step, j + ((q >> 1) & 1) * step, k + ((q >> 2) & 1) * step));
                inside[q as usize] = nval[cn[q as usize] as usize].g < 0.;
                nin += inside[q as usize] as i32;
            }
            if nin != 0 && nin != 8 {
                for tet in &KUHN {
                    let mut ins = [0usize; 4];
                    let mut outs = [0usize; 4];
                    let (mut ni, mut no) = (0, 0);
                    for &q in tet {
                        if inside[q] {
                            ins[ni] = q;
                            ni += 1;
                        } else {
                            outs[no] = q;
                            no += 1;
                        }
                    }
                    if ni == 0 || no == 0 {
                        continue;
                    }
                    let mut in_c = V3::ZERO;
                    let mut out_c = V3::ZERO;
                    for q in 0..ni {
                        in_c += cp(ins[q]) / ni as f64;
                    }
                    for q in 0..no {
                        out_c += cp(outs[q]) / no as f64;
                    }
                    let dir = out_c - in_c;
                    let mut emit = |mut e: [(usize, usize); 3]| {
                        let m0 = 0.5 * (cp(e[0].0) + cp(e[0].1));
                        let m1 = 0.5 * (cp(e[1].0) + cp(e[1].1));
                        let m2 = 0.5 * (cp(e[2].0) + cp(e[2].1));
                        if (m1 - m0).cross(m2 - m0).dot(dir) < 0. {
                            e.swap(1, 2);
                        }
                        tris.push([ekey(cn[e[0].0], cn[e[0].1]), ekey(cn[e[1].0], cn[e[1].1]), ekey(cn[e[2].0], cn[e[2].1])]);
                    };
                    if ni == 1 {
                        emit([(ins[0], outs[0]), (ins[0], outs[1]), (ins[0], outs[2])]);
                    } else if no == 1 {
                        emit([(ins[0], outs[0]), (ins[1], outs[0]), (ins[2], outs[0])]);
                    } else {
                        emit([(ins[0], outs[0]), (ins[0], outs[1]), (ins[1], outs[1])]);
                        emit([(ins[0], outs[0]), (ins[1], outs[1]), (ins[1], outs[0])]);
                    }
                }
            }
            tris.into_iter()
        })
        .collect();
    let mut edges: Vec<u64> = tris.iter().flat_map(|t| t.iter().copied()).collect();
    edges.par_sort_unstable();
    edges.dedup();
    let iters = skin.root_iterations.max(0);
    let verts_d: Vec<(F3, f32)> = edges
        .par_iter()
        .map(|&e| {
            let a = (e >> 32) as usize;
            let b = (e & 0xFFFF_FFFF) as usize;
            let pa = node_pos(ki(nodes[a]) as f64, kj(nodes[a]) as f64, kk(nodes[a]) as f64);
            let pb = node_pos(ki(nodes[b]) as f64, kj(nodes[b]) as f64, kk(nodes[b]) as f64);
            let (ga, gb) = (nval[a].g, nval[b].g);
            let (mut t, d) = if (nval[a].clip && nval[b].clip) || iters == 0 {
                let t = ga / (ga - gb);
                (t, ((1. - t) * nval[a].d as f64 + t * nval[b].d as f64) as f32)
            } else {
                field.root(pa, pb, ga, gb, iters)
            };
            t = t.clamp(0.01, 0.99);
            ((pa + t * (pb - pa)).to_f(), d)
        })
        .collect();
    let mut claim = Mesh { v: verts_d.iter().map(|x| x.0).collect(), t: vec![] };
    let mut dist: Vec<f32> = verts_d.iter().map(|x| x.1).collect();
    drop(verts_d);
    claim.t = tris
        .par_iter()
        .map(|t| {
            let f = |k: u64| edges.partition_point(|&x| x < k) as u32;
            [f(t[0]), f(t[1]), f(t[2])]
        })
        .collect();
    drop(tris);
    drop(edges);
    drop(nodes);
    drop(nval);
    drop(cells);

    // ---- D23 (a): a finer voxel near the skin (not below 0.05 mm).
    let mut fine = h;
    let mut round = 0;
    while round < skin.skin_refine && fine * 0.5 >= 0.05 - 1e-9 {
        if crate::cancel::requested() {
            return out;
        }
        refine_near_skin(&mut claim, &mut dist, &field, if round == 0 { 1. } else { 0.5 } * h);
        fine *= 0.5;
        round += 1;
    }
    out.stats.near_skin_voxel = fine;
    out.stats.mesh_s = t2.elapsed().as_secs_f64();

    // ---- S2: pinned Taubin smoothing.
    let t3 = Instant::now();
    let passes = (skin.smoothing.clamp(0., 1.) * 20.).round() as i32;
    let weights = |claim: &Mesh, dist: &[f32], pin: f64, full: f64, smooth_ramp: bool| -> Vec<f32> {
        let mut w: Vec<f32> = dist
            .iter()
            .map(|&d| {
                let mut x = ((d as f64 - pin) / (full - pin).max(1e-9)).clamp(0., 1.);
                if smooth_ramp {
                    x = x * x * (3. - 2. * x);
                }
                x as f32
            })
            .collect();
        let mut pinned = vec![false; claim.v.len()];
        for t in &claim.t {
            if (dist[t[0] as usize] as f64) < pin || (dist[t[1] as usize] as f64) < pin || (dist[t[2] as usize] as f64) < pin {
                pinned[t[0] as usize] = true;
                pinned[t[1] as usize] = true;
                pinned[t[2] as usize] = true;
            }
        }
        for v in 0..w.len() {
            if pinned[v] {
                w[v] = 0.;
            }
        }
        w
    };
    if passes > 0 {
        if skin_s > 0. {
            let pin_s = if skin.skin_pin > 0. { skin.skin_pin } else { (2. * fine).max(0.1) };
            let ramp =
                if skin.skin_ramp > 0. { skin.skin_ramp } else { (pin_s + 0.05).max(0.5 + (3. * h - 0.5) * (1. - skin_s) * (1. - skin_s)) };
            let mut w2 = weights(&claim, &dist, pin_s, ramp.max(pin_s + 1e-3), true);
            taubin(&mut claim, &w2, passes);
            for v in 0..w2.len() {
                w2[v] = (w2[v] as f64 * ((ramp + h - dist[v] as f64) / h).clamp(0., 1.)) as f32;
            }
            let extra = if skin.skin_extra_passes >= 0 { skin.skin_extra_passes } else { (40. * skin_s).round() as i32 };
            taubin(&mut claim, &w2, extra);
        } else {
            let w = weights(&claim, &dist, 1.5 * h, 3. * h, false);
            taubin(&mut claim, &w, passes);
        }
    }
    out.stats.smooth_s = t3.elapsed().as_secs_f64();
    out.stats.closure = closure_added;
    if claim.volume() < 0. {
        claim.flip();
    }
    out.stats.triangles = claim.t.len();
    out.stats.queries = queries.load(Ordering::Relaxed);
    out.mesh = claim;
    out
}

/// A closed UV sphere (tests).
pub fn uv_sphere(r: f64, nu: usize, nv: usize) -> Mesh {
    let mut m = Mesh::default();
    m.v.push([0., 0., r as f32]);
    for i in 1..nv {
        let th = std::f64::consts::PI * i as f64 / nv as f64;
        for j in 0..nu {
            let ph = 2. * std::f64::consts::PI * j as f64 / nu as f64;
            m.v.push([(r * th.sin() * ph.cos()) as f32, (r * th.sin() * ph.sin()) as f32, (r * th.cos()) as f32]);
        }
    }
    m.v.push([0., 0., -r as f32]);
    let ring = |i: usize, j: usize| (1 + (i - 1) * nu + (j % nu)) as u32;
    for j in 0..nu {
        m.t.push([0, ring(1, j), ring(1, j + 1)]);
    }
    for i in 1..nv - 1 {
        for j in 0..nu {
            m.t.push([ring(i, j), ring(i + 1, j), ring(i + 1, j + 1)]);
            m.t.push([ring(i, j), ring(i + 1, j + 1), ring(i, j + 1)]);
        }
    }
    let last = (m.v.len() - 1) as u32;
    for j in 0..nu {
        m.t.push([last, ring(nv - 1, j + 1), ring(nv - 1, j)]);
    }
    if m.volume() < 0. {
        m.flip();
    }
    m
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn claim_of_a_sphere_cap_is_closed_and_deterministic() {
        let sp = uv_sphere(10., 64, 32);
        let (o, many, deg) = sp.closed_by_index();
        assert_eq!((o, many, deg), (0, 0, 0));
        let facet_comp: Vec<i32> = (0..sp.t.len()).map(|f| if sp.centroid(f).z > 5. { 0 } else { -1 }).collect();
        let area: f64 = (0..sp.t.len()).filter(|&f| facet_comp[f] == 0).map(|f| sp.area(f)).sum();
        let region = Region { surface: sp.clone(), facet_comp, area: vec![area] };
        let tree = Bvh::new(&sp.v, &sp.t);
        let skin = Skin {
            depth: 0.,
            voxel: 0.6,
            smoothing: 0.5,
            max_cells: 1_000_000,
            skin_refine: 3,
            root_iterations: 4,
            allow_complement: true,
            simplify: 0.02,
            skin_smoothing: 0.75,
            skin_pin: -1.,
            skin_ramp: -1.,
            skin_extra_passes: -1,
            cone_deg: 75.,
            cone_normal_mm: 0.,
            cone_ramp: -1.,
        };
        let params = Params { skin, exclude: vec![] };
        let run = || {
            let part = PreparedPart { mesh: &sp, tree: &tree, outside: Mutex::new(vec![]) };
            nearest_cutter(&part, &region, 0, &params)
        };
        let a = run();
        let b = run();
        assert!(!a.mesh.t.is_empty());
        let (o, many, _) = a.mesh.closed_by_index();
        assert_eq!(o, 0, "open half-edges");
        assert_eq!(many, 0, "repeated half-edges");
        assert_eq!(a.mesh.v, b.mesh.v);
        assert_eq!(a.mesh.t, b.mesh.t);
    }
}
