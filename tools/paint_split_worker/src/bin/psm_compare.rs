// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The parity oracle of tests/design_paint_split_rust_worker.md 2.5 (O1-O8; O9 is `same`).
//!   psm-compare oracle <fixture_dir> <run_a> <run_b>   (e.g. cpp rust, or cpp cpp2 for C++ against itself)
//!   psm-compare same <dir_a> <dir_b>                    (bit identity of every .psm in two run directories)
//! Prints a JSON report on stdout; the exit code is 0 when every check holds.
use anyhow::{Context, Result};
use paint_split_worker::bvh::Bvh;
use paint_split_worker::psm::{read_manifest, read_psm};
use paint_split_worker::vec::{fd, Mesh, V3};
use rayon::prelude::*;
use serde_json::{json, Value};
use std::collections::HashMap;
use std::path::{Path, PathBuf};

struct Piece {
    mesh: Mesh,
    attr: Vec<i32>,
}

fn load(dir: &Path, name: &str) -> Result<Option<Piece>> {
    let p = dir.join(name);
    if !p.exists() {
        return Ok(None);
    }
    let (mesh, attr) = read_psm(&p)?;
    let attr = attr.unwrap_or_else(|| vec![0; mesh.t.len()]);
    Ok(Some(Piece { mesh, attr }))
}

fn sub(m: &Mesh, keep: impl Fn(usize) -> bool) -> Mesh {
    Mesh { v: m.v.clone(), t: (0..m.t.len()).filter(|&f| keep(f)).map(|f| m.t[f]).collect() }
}

/// Sample points of a surface: its vertices in use and its facet centroids.
fn samples(m: &Mesh) -> Vec<V3> {
    let mut used = vec![false; m.v.len()];
    let mut out = Vec::new();
    for (f, t) in m.t.iter().enumerate() {
        for &q in t {
            if !used[q as usize] {
                used[q as usize] = true;
                out.push(fd(m.v[q as usize]));
            }
        }
        out.push(m.centroid(f));
    }
    out
}

/// One-sided distances from a's samples to surface b: (max, mean).
fn one_sided(a: &Mesh, b: &Mesh) -> (f64, f64) {
    if a.t.is_empty() || b.t.is_empty() {
        return if a.t.is_empty() && b.t.is_empty() { (0., 0.) } else { (f64::INFINITY, f64::INFINITY) };
    }
    let tree = Bvh::new(&b.v, &b.t);
    let s = samples(a);
    let d: Vec<f64> = s.par_iter().map(|p| tree.sq_dist(*p).sqrt()).collect();
    let max = d.iter().cloned().fold(0., f64::max);
    (max, d.iter().sum::<f64>() / d.len() as f64)
}

fn hausdorff(a: &Mesh, b: &Mesh) -> (f64, f64) {
    let (m1, a1) = one_sided(a, b);
    let (m2, a2) = one_sided(b, a);
    (m1.max(m2), 0.5 * (a1 + a2))
}

/// ps_roughness: the mean angle (deg) between neighbouring triangles' normals, weighted by edge length.
fn roughness(m: &Mesh) -> f64 {
    let mut faces: HashMap<u64, Vec<usize>> = HashMap::new();
    for (f, t) in m.t.iter().enumerate() {
        for k in 0..3 {
            let (a, b) = (t[k].min(t[(k + 1) % 3]), t[k].max(t[(k + 1) % 3]));
            faces.entry(((a as u64) << 32) | b as u64).or_default().push(f);
        }
    }
    let (mut sum, mut wsum) = (0., 0.);
    for (e, fs) in &faces {
        if fs.len() != 2 {
            continue;
        }
        let n0 = m.face_normal_f(fs[0]);
        let n1 = m.face_normal_f(fs[1]);
        let d = n0.dot(n1);
        if !d.is_finite() {
            continue;
        }
        let l = (fd(m.v[(e >> 32) as usize]) - fd(m.v[(e & 0xFFFF_FFFF) as usize])).norm();
        sum += l * d.clamp(-1., 1.).acos();
        wsum += l;
    }
    if wsum > 0. {
        sum / wsum * 180. / std::f64::consts::PI
    } else {
        0.
    }
}

/// The seam: vertices and midpoints of edges shared by a source facet and a cut facet.
fn seam_points(p: &Piece) -> Vec<V3> {
    let mut side: HashMap<u64, u8> = HashMap::new();
    for (f, t) in p.mesh.t.iter().enumerate() {
        for k in 0..3 {
            let (a, b) = (t[k].min(t[(k + 1) % 3]), t[k].max(t[(k + 1) % 3]));
            *side.entry(((a as u64) << 32) | b as u64).or_default() |= if p.attr[f] >= 0 { 1 } else { 2 };
        }
    }
    let mut pts = Vec::new();
    for (e, m) in side {
        if m == 3 {
            let a = fd(p.mesh.v[(e >> 32) as usize]);
            let b = fd(p.mesh.v[(e & 0xFFFF_FFFF) as usize]);
            pts.push(a);
            pts.push(0.5 * (a + b));
        }
    }
    pts
}

fn dist_to_polylines(loops: &[Vec<[f64; 3]>], q: V3) -> f64 {
    let mut best = f64::MAX;
    for l in loops {
        for i in 0..l.len() {
            let a = V3 { x: l[i][0], y: l[i][1], z: l[i][2] };
            let j = (i + 1) % l.len();
            let b = V3 { x: l[j][0], y: l[j][1], z: l[j][2] };
            let ab = b - a;
            let t = if ab.norm2() > 0. { ((q - a).dot(ab) / ab.norm2()).clamp(0., 1.) } else { 0. };
            best = best.min((a + t * ab - q).norm());
        }
    }
    best
}

/// The paint line of component c from the surface itself (two-point polylines): the edges between its facets and others.
fn paint_line(surface: &Mesh, facet_comp: &[i32], c: i32) -> Vec<Vec<[f64; 3]>> {
    let mut side: HashMap<u64, u8> = HashMap::new();
    for (f, t) in surface.t.iter().enumerate() {
        for k in 0..3 {
            let (a, b) = (t[k].min(t[(k + 1) % 3]), t[k].max(t[(k + 1) % 3]));
            *side.entry(((a as u64) << 32) | b as u64).or_default() |= if facet_comp[f] == c { 1 } else { 2 };
        }
    }
    let p = |i: u64| {
        let v = surface.v[i as usize];
        [v[0] as f64, v[1] as f64, v[2] as f64]
    };
    side.into_iter().filter(|(_, m)| *m == 3).map(|(e, _)| vec![p(e >> 32), p(e & 0xFFFF_FFFF)]).collect()
}

fn quantile(mut v: Vec<f64>, q: f64) -> f64 {
    if v.is_empty() {
        return 0.;
    }
    v.sort_by(|a, b| a.partial_cmp(b).unwrap());
    v[((v.len() - 1) as f64 * q).round() as usize]
}

/// Per source-part facet, the area of piece facets lying on it (centroid lookup), for the provenance comparison.
fn source_area(p: &Piece, part_tree: &Bvh) -> HashMap<i32, f64> {
    let mut out: HashMap<i32, f64> = HashMap::new();
    let hits: Vec<(i32, f64)> = (0..p.mesh.t.len())
        .into_par_iter()
        .filter(|&f| p.attr[f] >= 0)
        .map(|f| (part_tree.closest(p.mesh.centroid(f)).1, p.mesh.area(f)))
        .collect();
    for (f, a) in hits {
        *out.entry(f).or_default() += a;
    }
    out
}

/// Rust provenance only: the share of source-tagged facets whose attribute names the part facet they lie on.
fn face_id_valid(p: &Piece, part: &Mesh, part_tree: &Bvh) -> f64 {
    let tagged: Vec<usize> = (0..p.mesh.t.len()).filter(|&f| p.attr[f] >= 0).collect();
    if tagged.is_empty() {
        return 1.;
    }
    let good = tagged
        .par_iter()
        .filter(|&&f| {
            let a = p.attr[f] as usize;
            if a >= part.t.len() {
                return false;
            }
            let g = p.mesh.centroid(f);
            let [x, y, z] = part.tri(a);
            let c = paint_split_worker::bvh::closest_point_on_triangle(g, x, y, z);
            let d = (c - g).norm2();
            d <= 1e-8 || d <= part_tree.sq_dist(g) + 1e-10
        })
        .count();
    good as f64 / tagged.len() as f64
}

fn area_where(p: &Piece, src: bool) -> f64 {
    (0..p.mesh.t.len()).filter(|&f| (p.attr[f] >= 0) == src).map(|f| p.mesh.area(f)).sum()
}

fn oracle(fx: PathBuf, ra: String, rb: String) -> Result<bool> {
    let man = read_manifest(&fx)?;
    let (part, _) = read_psm(&fx.join(&man.part))?;
    let part_tree = Bvh::new(&part.v, &part.t);
    let (surface, fc) = read_psm(&fx.join(&man.surface))?;
    let facet_comp = fc.unwrap_or_default();
    let da = fx.join(&ra);
    let db = fx.join(&rb);
    let res_a: Value = serde_json::from_str(&std::fs::read_to_string(da.join("result.json")).context("result a")?)?;
    let res_b: Value = serde_json::from_str(&std::fs::read_to_string(db.join("result.json")).context("result b")?)?;
    let n = man.comps.len();
    let mut checks: Vec<Value> = Vec::new();
    let mut all_ok = true;
    let mut push = |name: &str, ok: bool, detail: Value, checks: &mut Vec<Value>| {
        all_ok &= ok;
        checks.push(json!({ "check": name, "ok": ok, "detail": detail }));
    };
    let count = |d: &Path, pre: &str| (0..).take_while(|i| d.join(format!("{pre}_{i}.psm")).exists()).count();
    // O1
    let (pa, pb) = (count(&da, "piece"), count(&db, "piece"));
    let (la, lb) = (count(&da, "loose"), count(&db, "loose"));
    let body_a = load(&da, "body.psm")?;
    let body_b = load(&db, "body.psm")?;
    push(
        "O1 pieces/body/loose",
        pa == pb && pa == n && la == lb && body_a.is_some() && body_b.is_some(),
        json!({ "pieces": [pa, pb], "loose": [la, lb], "comps": n }),
        &mut checks,
    );
    let src_vol = part.volume();
    let (mut o2, mut o4, mut o5, mut o6, mut o7, mut o8) = (vec![], vec![], vec![], vec![], vec![], vec![]);
    let (mut o2_ok, mut o4_ok, mut o5_ok, mut o6_ok, mut o7_ok, mut o8_ok) = (true, true, true, true, true, true);
    let (mut sum_a, mut sum_b) = (0., 0.);
    let voxel = if man.skin.voxel > 0. { man.skin.voxel } else { 0.6 };
    let mut names: Vec<String> = (0..pa.min(pb)).map(|k| format!("piece_{k}.psm")).collect();
    names.push("body.psm".into());
    for i in 0..la.min(lb) {
        names.push(format!("loose_{i}.psm"));
    }
    let rust_b = res_b["engine"] == "rust";
    for name in &names {
        let (Some(a), Some(b)) = (load(&da, name)?, load(&db, name)?) else {
            continue;
        };
        let (va, vb) = (a.mesh.volume(), b.mesh.volume());
        sum_a += va;
        sum_b += vb;
        let tol = (0.005 * va.abs()).max(5.);
        let ok2 = (va - vb).abs() <= tol;
        o2_ok &= ok2;
        o2.push(json!({ "mesh": name, "a": va, "b": vb, "diff": vb - va, "rel": (vb - va) / va, "ok": ok2 }));
        for (run, p) in [(&ra, &a), (&rb, &b)] {
            let (open, many, degen) = p.mesh.closed_by_index();
            let ok8 = open == 0 && many == 0 && degen == 0;
            o8_ok &= ok8;
            o8.push(json!({ "mesh": name, "run": run, "open": open, "repeated": many, "degenerate": degen, "ok": ok8 }));
        }
        let ca = sub(&a.mesh, |f| a.attr[f] < 0);
        let cb = sub(&b.mesh, |f| b.attr[f] < 0);
        let (hmax, hmean) = hausdorff(&ca, &cb);
        let ok4 = hmax <= 0.5 * voxel + 1e-9 && hmean <= 0.1 * voxel + 1e-9;
        o4_ok &= ok4;
        o4.push(json!({ "mesh": name, "hausdorff_max": hmax, "hausdorff_mean": hmean, "cut_tris": [ca.t.len(), cb.t.len()], "ok": ok4 }));
        let (ra7, rb7) = (roughness(&ca), roughness(&cb));
        let ok7 = (ra7 - rb7).abs() <= 1.;
        o7_ok &= ok7;
        o7.push(json!({ "mesh": name, "a_deg": ra7, "b_deg": rb7, "ok": ok7 }));
        let (sa, sb) = (source_area(&a, &part_tree), source_area(&b, &part_tree));
        let tot_a: f64 = sa.values().sum();
        let tot_b: f64 = sb.values().sum();
        let mut common = 0.;
        for (f, x) in &sa {
            if let Some(y) = sb.get(f) {
                common += x.min(*y);
            }
        }
        let jacc = common / (tot_a + tot_b - common).max(1e-12);
        let (cut_a, cut_b) = (area_where(&a, false), area_where(&b, false));
        let ok6 = jacc >= 0.999 && (tot_a - tot_b).abs() <= 0.01 * tot_a.max(1e-9);
        o6_ok &= ok6;
        let fid = if rust_b { json!(face_id_valid(&b, &part, &part_tree)) } else { Value::Null };
        o6.push(json!({ "mesh": name, "skin_area": [tot_a, tot_b], "cut_area": [cut_a, cut_b], "source_facet_overlap": jacc,
                        "b_face_id_valid": fid, "ok": ok6 }));
        if let Some(k) = name.strip_prefix("piece_").and_then(|s| s.strip_suffix(".psm")).and_then(|s| s.parse::<usize>().ok()) {
            let c = man.comps[k];
            let derived;
            let loops = if man.components[c as usize].loops.is_empty() {
                derived = paint_line(&surface, &facet_comp, c);
                &derived
            } else {
                &man.components[c as usize].loops
            };
            if !loops.is_empty() {
                let da5: Vec<f64> = seam_points(&a).par_iter().map(|q| dist_to_polylines(loops, *q)).collect();
                let db5: Vec<f64> = seam_points(&b).par_iter().map(|q| dist_to_polylines(loops, *q)).collect();
                let (ma, mb) = (da5.iter().cloned().fold(0., f64::max), db5.iter().cloned().fold(0., f64::max));
                let (qa, qb) = (quantile(da5.clone(), 0.99), quantile(db5.clone(), 0.99));
                let (mna, mnb) = (da5.iter().sum::<f64>() / da5.len().max(1) as f64, db5.iter().sum::<f64>() / db5.len().max(1) as f64);
                let ok5 = mb <= ma + 0.02 && (mb <= 0.1 || ma > 0.1);
                o5_ok &= ok5;
                o5.push(json!({ "mesh": name, "max": [ma, mb], "p99": [qa, qb], "mean": [mna, mnb], "ok": ok5 }));
            }
        }
    }
    push("O2 volumes", o2_ok, json!(o2), &mut checks);
    let rel_a = (sum_a - src_vol) / src_vol;
    let rel_b = (sum_b - src_vol) / src_vol;
    push(
        "O3 conservation",
        rel_a.abs() <= 1e-5 && rel_b.abs() <= 1e-5,
        json!({ "source": src_vol, "rel_a": rel_a, "rel_b": rel_b, "note": "1e-5 relative: paint_split_assign_nearest_multi's own rule (the design table says 1e-6)" }),
        &mut checks,
    );
    push("O4 cut surface", o4_ok, json!(o4), &mut checks);
    push("O5 seam", o5_ok, json!(o5), &mut checks);
    push("O6 provenance", o6_ok, json!(o6), &mut checks);
    push("O7 roughness", o7_ok, json!(o7), &mut checks);
    push("O8 output contract", o8_ok, json!(o8), &mut checks);
    let mut claims = Vec::new();
    for k in 0..n {
        let name = format!("claim_{k}.psm");
        if let (Some(a), Some(b)) = (load(&da, &name)?, load(&db, &name)?) {
            let (hmax, hmean) = hausdorff(&a.mesh, &b.mesh);
            // Where the claims part: samples of either more than 0.05 mm from the other, and the worst one's distances to
            // this component's selected skin S and to the rest U (exclusions as in the pass).
            let c = man.comps[k];
            let excl = &man.comps[..k];
            let s_m = sub(&surface, |f| facet_comp[f] == c);
            let u_m = sub(&surface, |f| facet_comp[f] != c && (facet_comp[f] < 0 || !excl.contains(&facet_comp[f])));
            let (ts, tu) = (Bvh::new(&s_m.v, &s_m.t), Bvh::new(&u_m.v, &u_m.t));
            let ta = Bvh::new(&a.mesh.v, &a.mesh.t);
            let tb = Bvh::new(&b.mesh.v, &b.mesh.t);
            let mut far: Vec<(f64, V3)> = samples(&a.mesh).par_iter().map(|p| (tb.sq_dist(*p).sqrt(), *p)).filter(|x| x.0 > 0.05).collect();
            far.extend(samples(&b.mesh).par_iter().map(|p| (ta.sq_dist(*p).sqrt(), *p)).filter(|x| x.0 > 0.05).collect::<Vec<_>>());
            far.sort_by(|x, y| y.0.partial_cmp(&x.0).unwrap());
            let worst: Vec<Value> = far
                .iter()
                .take(5)
                .map(|(d, p)| {
                    let (ds, du) = (ts.sq_dist(*p).sqrt(), tu.sq_dist(*p).sqrt());
                    json!({ "dist": d, "at": [p.x, p.y, p.z], "ds": ds, "du": du, "ds_minus_du": ds - du })
                })
                .collect();
            claims.push(json!({ "claim": k, "tris": [a.mesh.t.len(), b.mesh.t.len()], "volume": [a.mesh.volume(), b.mesh.volume()],
                                "hausdorff_max": hmax, "hausdorff_mean": hmean, "samples_over_0_05": far.len(), "worst": worst }));
        }
    }
    let report = json!({
        "fixture": man.name, "a": ra, "b": rb, "all_ok": all_ok, "checks": checks, "claims_diagnostic": claims,
        "engine_s": [res_a["engine_s"], res_b["engine_s"]], "peak_rss_mb": [res_a["peak_rss_mb"], res_b["peak_rss_mb"]],
    });
    println!("{}", serde_json::to_string_pretty(&report)?);
    Ok(all_ok)
}

fn same(a: PathBuf, b: PathBuf) -> Result<bool> {
    let mut files: Vec<String> = std::fs::read_dir(&a)?
        .filter_map(|e| e.ok())
        .map(|e| e.file_name().to_string_lossy().to_string())
        .filter(|n| n.ends_with(".psm"))
        .collect();
    files.sort();
    let mut diff = Vec::new();
    for f in &files {
        let x = std::fs::read(a.join(f))?;
        let y = std::fs::read(b.join(f)).unwrap_or_default();
        if x != y {
            diff.push(f.clone());
        }
    }
    println!("{}", json!({ "files": files.len(), "differ": diff, "identical": diff.is_empty() }));
    Ok(diff.is_empty())
}

fn main() -> Result<()> {
    let a: Vec<String> = std::env::args().collect();
    let ok = match a.get(1).map(|s| s.as_str()) {
        Some("oracle") if a.len() == 5 => oracle(PathBuf::from(&a[2]), a[3].clone(), a[4].clone())?,
        Some("same") if a.len() == 4 => same(PathBuf::from(&a[2]), PathBuf::from(&a[3]))?,
        _ => anyhow::bail!("usage: psm-compare oracle <fixture> <run_a> <run_b> | same <dir_a> <dir_b>"),
    };
    std::process::exit(if ok { 0 } else { 1 });
}
