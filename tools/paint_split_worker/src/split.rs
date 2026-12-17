// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The one-pass split, a port of paint_split_assign_nearest_multi (src/libslic3r/PaintSplit.cpp): claims in parallel
//! (claim k with comps[0..k) excluded), the part and the claims imported once, piece k = rest AND claim k (only the
//! components carrying region k's selection), the rest loses it; what is left falls into connected pieces, the
//! biggest is the body. Provenance comes from Manifold's runOriginalID + faceID: the source facet index, -1 on the cut.
use crate::bvh::Bvh;
use crate::field::{nearest_cutter, Claim, ClaimStats, Params, PreparedPart, Region};
use crate::mf::{Export, Mf};
use crate::psm::Skin;
use crate::vec::{Mesh, V3};
use rayon::prelude::*;
use serde::Serialize;
use std::sync::Mutex;
use std::time::Instant;

#[derive(Clone, Debug, Default, Serialize)]
pub struct Times {
    pub field: f64,
    pub mesh: f64,
    pub smooth_import: f64,
    pub cut: f64,
}

#[derive(Clone, Debug, Default, Serialize)]
pub struct TotalTimes {
    pub repair: f64,
    pub field: f64,
    pub mesh: f64,
    pub smooth: f64,
    pub cut: f64,
    pub export: f64,
    // Inside `cut` (Manifold evaluates lazily; each is forced where it is timed):
    pub import_part: f64,
    pub import_claims: f64,
    pub intersect_decompose: f64,
    pub carry_test: f64,
    pub union_and_rest: f64,
    pub rest_decompose: f64,
}

pub struct Out {
    pub mesh: Mesh,
    pub attr: Vec<i32>,
}

#[derive(Default)]
pub struct Multi {
    pub error: Option<(&'static str, String)>, // PaintSplitError name, detail
    pub bad_index: i32,
    pub pieces: Vec<Out>,
    pub piece_volume: Vec<f64>,
    pub body: Option<Out>,
    pub body_volume: f64,
    pub loose: Vec<Out>,
    pub loose_volume: f64,
    pub source_volume: f64,
    pub returned_components: i32,
    pub specks: usize,
    pub warnings: Vec<&'static str>,
    pub times: Vec<Times>,
    pub claims: Vec<ClaimStats>,
    pub claim_meshes: Vec<Claim>,
    pub total: TotalTimes,
    pub provenance_face_id: bool,
    pub claims_reused: usize,
}

/// Per facet: the source facet index (-1 = cut face). With `face_id` imports Manifold's faceID names it; otherwise
/// (the default, C++-identical import) the facet's centroid is looked up on the part (the design's fallback, 2.2).
fn tagged(e: Export, src_id: u32, face_id: bool, part_tree: &Bvh) -> Out {
    let attr = (0..e.mesh.t.len())
        .into_par_iter()
        .map(|f| {
            if e.orig[f] != src_id {
                -1
            } else if face_id && e.face_id[f] != u64::MAX {
                e.face_id[f] as i32
            } else {
                part_tree.closest(e.mesh.centroid(f)).1
            }
        })
        .collect();
    Out { mesh: e.mesh, attr }
}

pub fn pass_params(skin: &Skin, comps: &[i32], k: usize) -> Params {
    Params { skin: skin.clone(), exclude: comps[..k.min(comps.len())].to_vec() }
}

pub fn assign_nearest_multi(part_mesh: &Mesh, region: &Region, comps: &[i32], skin: &Skin, keep_claims: bool, face_id: bool) -> Multi {
    assign_nearest_multi_with(part_mesh, region, comps, skin, keep_claims, face_id, None)
}

/// The same with the claims given, all of them (diagnostics: another engine's claims through these booleans).
pub fn assign_nearest_multi_with(
    part_mesh: &Mesh,
    region: &Region,
    comps: &[i32],
    skin: &Skin,
    keep_claims: bool,
    face_id: bool,
    given: Option<Vec<(Mesh, bool)>>,
) -> Multi {
    let g = given.map(|g| g.into_iter().map(Some).collect());
    assign_nearest_multi_given(part_mesh, region, comps, skin, keep_claims, face_id, g)
}

fn canceled(out: &mut Multi) -> bool {
    if crate::cancel::requested() {
        out.error = Some(("Canceled", String::new()));
        return true;
    }
    false
}

/// The pass with some claims given (per comps entry, None = compute): Show cut's claims reused by Apply (`serve`).
/// The part is repaired first, as paint_split_prepare_part does (a part closed by its indices is used as it is).
pub fn assign_nearest_multi_given(
    part_mesh: &Mesh,
    region: &Region,
    comps: &[i32],
    skin: &Skin,
    keep_claims: bool,
    face_id: bool,
    given: Option<Vec<Option<(Mesh, bool)>>>,
) -> Multi {
    let mut out = Multi { bad_index: -1, ..Default::default() };
    let n = comps.len();
    if n == 0 {
        out.error = Some(("EmptyMask", String::new()));
        return out;
    }
    let t_stage = Instant::now();
    crate::progress::set("repair", -1, 0.);
    let (fixed, rst) = crate::repair::repair(part_mesh);
    if !rst.ok {
        out.error = Some(("RepairFailed", format!("{rst:?}")));
        return out;
    }
    if rst.needed {
        out.warnings.push("Repaired");
    }
    let part_mesh: &Mesh = fixed.as_ref().unwrap_or(part_mesh);
    let tree = Bvh::new(&part_mesh.v, &part_mesh.t);
    let part = PreparedPart { mesh: part_mesh, tree: &tree, outside: Mutex::new(vec![]) };
    out.total.repair = t_stage.elapsed().as_secs_f64();

    let mut given = given.unwrap_or_default();
    given.resize_with(n, || None);
    let reused: Vec<bool> = given.iter().map(|g| g.is_some()).collect();
    crate::progress::set("field", -1, 0.);
    let claims: Vec<Claim> = given
        .into_iter()
        .enumerate()
        .collect::<Vec<_>>()
        .into_par_iter()
        .map(|(k, g)| match g {
            Some((mesh, complement)) => Claim { mesh, complement, stats: ClaimStats::default() },
            None => nearest_cutter(&part, region, comps[k], &pass_params(skin, comps, k)),
        })
        .collect();
    if canceled(&mut out) {
        return out;
    }
    out.times = vec![Times::default(); n];
    for k in 0..n {
        let st = &claims[k].stats;
        out.times[k].field = st.setup_s + st.field_s;
        out.times[k].mesh = st.mesh_s;
        out.times[k].smooth_import = st.smooth_s;
        out.total.field += out.times[k].field;
        out.total.mesh += out.times[k].mesh;
        out.total.smooth += out.times[k].smooth_import;
        out.claims.push(st.clone());
        if claims[k].mesh.t.is_empty() {
            out.error = Some(("VoxelFailed", format!("claim {k} empty")));
            out.bad_index = k as i32;
            return out;
        }
    }

    let t_cut = Instant::now();
    let (m, src_id) = match Mf::import_ext(part_mesh, face_id) {
        Some((m, id)) if m.ok() && !m.is_empty() => (m, id),
        _ => {
            out.error = Some(("NonManifold", "the part did not import".into()));
            return out;
        }
    };
    out.source_volume = m.volume();
    out.total.import_part = t_cut.elapsed().as_secs_f64();
    let t_ci = Instant::now();
    let imported: Vec<(Option<Mf>, f64)> =
        claims
            .par_iter()
            .map(|c| {
                let t0 = Instant::now();
                let r = Mf::import(&c.mesh).filter(|x| x.ok() && !x.is_empty()).map(|x| {
                    if skin.simplify > 0. {
                        x.simplify(skin.simplify)
                    } else {
                        x
                    }
                });
                (r, t0.elapsed().as_secs_f64())
            })
            .collect();
    let mut cm: Vec<Mf> = Vec::with_capacity(n);
    for (k, (c, s)) in imported.into_iter().enumerate() {
        match c {
            Some(c) => {
                out.claims[k].simplified = c.num_tri();
                out.times[k].smooth_import += s;
                cm.push(c);
            }
            None => {
                out.error = Some(("VoxelFailed", format!("Manifold refused claim {}", k + 1)));
                out.bad_index = k as i32;
                return out;
            }
        }
    }

    out.total.import_claims = t_ci.elapsed().as_secs_f64();
    out.claims_reused = reused.iter().filter(|&&r| r).count();
    let mut rest = m.clone();
    let mut piece_m: Vec<Mf> = Vec::with_capacity(n);
    for k in 0..n {
        if canceled(&mut out) {
            return out;
        }
        crate::progress::set("boolean", k as i32, k as f64 / n as f64);
        let t0 = Instant::now();
        let sel: Vec<(V3, f64)> = (0..region.surface.t.len())
            .filter(|&f| region.facet_comp[f] == comps[k])
            .map(|f| (region.surface.centroid(f), region.surface.area(f)))
            .collect();
        let sel_area = region.area[comps[k] as usize];
        let t_i = Instant::now();
        let cut = if claims[k].complement { rest.minus(&cm[k]) } else { rest.and(&cm[k]) };
        let comps_k = cut.decompose();
        out.total.intersect_decompose += t_i.elapsed().as_secs_f64();
        let t_c = Instant::now();
        let mut kept: Vec<Mf> = Vec::new();
        for pc in comps_k {
            let (lo, hi) = pc.bbox();
            let near_sel = sel.iter().any(|(g, _)| {
                g.x >= lo[0] - 1e-3
                    && g.y >= lo[1] - 1e-3
                    && g.z >= lo[2] - 1e-3
                    && g.x <= hi[0] + 1e-3
                    && g.y <= hi[1] + 1e-3
                    && g.z <= hi[2] + 1e-3
            });
            let mut a = 0.;
            if near_sel {
                let e = pc.export();
                let tree = Bvh::new(&e.mesh.v, &e.mesh.t);
                a = sel.par_iter().map(|(g, ga)| if tree.sq_dist(*g) <= 1e-6 { *ga } else { 0. }).sum::<f64>();
            }
            if a >= 0.01 * sel_area {
                kept.push(pc);
            } else {
                out.returned_components += 1;
            }
        }
        if kept.is_empty() {
            out.error = Some(("EmptyPiece", format!("region {}", k + 1)));
            out.bad_index = k as i32;
            return out;
        }
        out.total.carry_test += t_c.elapsed().as_secs_f64();
        let t_u = Instant::now();
        let piece = Mf::union_all(&kept);
        if !piece.ok() {
            out.error = Some(("BooleanFailed", format!("piece status {}", piece.status())));
            return out;
        }
        rest = rest.minus(&piece);
        let _ = rest.status();
        if !rest.ok() {
            out.error = Some(("BooleanFailed", format!("rest status {}", rest.status())));
            return out;
        }
        out.piece_volume.push(piece.volume());
        out.total.union_and_rest += t_u.elapsed().as_secs_f64();
        piece_m.push(piece);
        out.times[k].cut = t0.elapsed().as_secs_f64();
    }
    if canceled(&mut out) {
        return out;
    }
    crate::progress::set("rest", -1, 1.);
    let t_rd = Instant::now();
    let fast_rest = std::env::var("PSW_FAST_REST").is_ok();
    let speck = 0.01f64.max(1e-7 * out.source_volume);
    if fast_rest {
        // The rest is only exported, never cut again: export it once and split it into connected pieces here, instead of
        // Manifold::Decompose, which costs O(components x mesh) (900+ specks on the owner's figure).
        let e = rest.export();
        let nv = e.mesh.v.len();
        let mut parent: Vec<u32> = (0..nv as u32).collect();
        fn find(p: &mut [u32], mut x: u32) -> u32 {
            while p[x as usize] != x {
                p[x as usize] = p[p[x as usize] as usize];
                x = p[x as usize];
            }
            x
        }
        for t in &e.mesh.t {
            for k in 1..3 {
                let (a, b) = (find(&mut parent, t[0]), find(&mut parent, t[k]));
                if a != b {
                    parent[a.max(b) as usize] = a.min(b);
                }
            }
        }
        let mut comp_of: Vec<i64> = vec![-1; nv];
        let mut roots: Vec<u32> = Vec::new();
        let mut tris: Vec<Vec<usize>> = Vec::new();
        let mut vol: Vec<f64> = Vec::new();
        for (f, t) in e.mesh.t.iter().enumerate() {
            let r = find(&mut parent, t[0]) as usize;
            if comp_of[r] < 0 {
                comp_of[r] = roots.len() as i64;
                roots.push(r as u32);
                tris.push(Vec::new());
                vol.push(0.);
            }
            let c = comp_of[r] as usize;
            tris[c].push(f);
            let p = |i: u32| {
                let q = e.pos64[i as usize];
                V3 { x: q[0], y: q[1], z: q[2] }
            };
            vol[c] += p(t[0]).dot(p(t[1]).cross(p(t[2]))) / 6.;
        }
        let kept: Vec<usize> = (0..vol.len()).filter(|&c| vol[c] > speck).collect();
        out.specks = vol.len() - kept.len();
        if kept.is_empty() {
            out.error = Some(("EmptyBody", String::new()));
            return out;
        }
        let body_c = *kept.iter().max_by(|a, b| vol[**a].partial_cmp(&vol[**b]).unwrap()).unwrap();
        out.total.rest_decompose = t_rd.elapsed().as_secs_f64();
        out.total.cut = t_cut.elapsed().as_secs_f64();
        let t_exp = Instant::now();
        let sub_out = |c: usize| -> Out {
            let mut map: Vec<u32> = vec![u32::MAX; nv];
            let mut m = Mesh::default();
            let mut orig = Vec::new();
            for &f in &tris[c] {
                let t = e.mesh.t[f];
                let mut nt = [0u32; 3];
                for k in 0..3 {
                    let v = t[k] as usize;
                    if map[v] == u32::MAX {
                        map[v] = m.v.len() as u32;
                        m.v.push(e.mesh.v[v]);
                    }
                    nt[k] = map[v];
                }
                m.t.push(nt);
                orig.push(e.orig[f]);
            }
            let attr = (0..m.t.len()).map(|f| if orig[f] != src_id { -1 } else { tree.closest(m.centroid(f)).1 }).collect();
            Out { mesh: m, attr }
        };
        let mut rest_c: Vec<usize> = vec![body_c];
        rest_c.extend(kept.iter().copied().filter(|&c| c != body_c));
        let mut rest_out: Vec<Out> = rest_c.par_iter().map(|&c| sub_out(c)).collect();
        out.pieces = piece_m.par_iter().map(|m| tagged(m.export(), src_id, face_id, &tree)).collect();
        out.loose = rest_out.split_off(1);
        out.body = rest_out.pop();
        out.body_volume = vol[body_c];
        out.loose_volume = rest_c[1..].iter().map(|&c| vol[c]).sum();
        out.total.export = t_exp.elapsed().as_secs_f64();
    } else {
        let mut parts: Vec<Mf> = Vec::new();
        for p in rest.decompose() {
            if p.volume() > speck {
                parts.push(p);
            } else {
                out.specks += 1;
            }
        }
        if parts.is_empty() {
            out.error = Some(("EmptyBody", String::new()));
            return out;
        }
        let mut body_idx = 0;
        let vols: Vec<f64> = parts.iter().map(|p| p.volume()).collect();
        for j in 1..parts.len() {
            if vols[j] > vols[body_idx] {
                body_idx = j;
            }
        }
        out.total.rest_decompose = t_rd.elapsed().as_secs_f64();
        out.total.cut = t_cut.elapsed().as_secs_f64();
        // The exports, in parallel.
        let t_exp = Instant::now();
        let mut jobs: Vec<&Mf> = piece_m.iter().collect();
        jobs.push(&parts[body_idx]);
        let loose_idx: Vec<usize> = (0..parts.len()).filter(|&j| j != body_idx).collect();
        for &j in &loose_idx {
            jobs.push(&parts[j]);
        }
        let mut exported: Vec<Out> = jobs.par_iter().map(|m| tagged(m.export(), src_id, face_id, &tree)).collect();
        let loose: Vec<Out> = exported.split_off(n + 1);
        out.body = exported.pop();
        out.pieces = exported;
        out.loose = loose;
        out.body_volume = vols[body_idx];
        out.loose_volume = loose_idx.iter().map(|&j| vols[j]).sum();
        out.total.export = t_exp.elapsed().as_secs_f64();
    }
    out.provenance_face_id = face_id;
    if !out.loose.is_empty() {
        out.warnings.push("LoosePieces");
    }
    let total: f64 = out.body_volume + out.loose_volume + out.piece_volume.iter().sum::<f64>();
    if (total - out.source_volume).abs() > 1e-5 * out.source_volume.abs() + 0.01 * out.specks as f64 + 1e-9 {
        out.warnings.push("VolumeMismatch");
    }
    if keep_claims {
        out.claim_meshes = claims;
    }
    out
}
