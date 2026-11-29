// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! paint_split_worker, P0 spike (tests/design_paint_split_rust_worker.md):
//!   paint_split_worker run <fixture_dir> [--out <name>] [--threads <n>] [--no-claims]
//!   paint_split_worker version
//! `run` reads <fixture_dir>/{manifest.json, part.psm, surface.psm} (written by the C++ hidden test
//! [PaintSplitWorkerDump]), runs the default (sparse nearest-skin) one-pass Paint Split and writes
//! <fixture_dir>/<out>/{piece_K.psm, body.psm, loose_I.psm, claim_K.psm, result.json}; the piece / body / loose
//! attribute is the source facet index (-1 = cut face).
use paint_split_worker::{field, psm, split, vec};

use anyhow::{bail, Result};
use serde_json::json;
use std::path::PathBuf;
use std::time::Instant;

pub const ENGINE_VERSION: u32 = 3; // the integer paint_split_claim_key hashes (R3)
pub const PROTOCOL: u32 = 1;

#[repr(C)]
#[allow(non_snake_case)]
struct ProcessMemoryCounters {
    cb: u32,
    PageFaultCount: u32,
    PeakWorkingSetSize: usize,
    WorkingSetSize: usize,
    QuotaPeakPagedPoolUsage: usize,
    QuotaPagedPoolUsage: usize,
    QuotaPeakNonPagedPoolUsage: usize,
    QuotaNonPagedPoolUsage: usize,
    PagefileUsage: usize,
    PeakPagefileUsage: usize,
}

#[cfg(windows)]
#[link(name = "kernel32")]
extern "system" {
    fn GetCurrentProcess() -> *mut std::ffi::c_void;
    fn K32GetProcessMemoryInfo(h: *mut std::ffi::c_void, pmc: *mut ProcessMemoryCounters, cb: u32) -> i32;
}

fn peak_rss_mb() -> f64 {
    #[cfg(windows)]
    unsafe {
        let mut p: ProcessMemoryCounters = std::mem::zeroed();
        p.cb = std::mem::size_of::<ProcessMemoryCounters>() as u32;
        if K32GetProcessMemoryInfo(GetCurrentProcess(), &mut p, p.cb) != 0 {
            return p.PeakWorkingSetSize as f64 / (1024. * 1024.);
        }
    }
    0.
}

fn run(dir: PathBuf, out_name: String, keep_claims: bool, face_id: bool, claims_from: Option<String>) -> Result<()> {
    let t_proc = Instant::now();
    let man = psm::read_manifest(&dir)?;
    let (part, _) = psm::read_psm(&dir.join(&man.part))?;
    let (surface, fc) = psm::read_psm(&dir.join(&man.surface))?;
    let Some(facet_comp) = fc else { bail!("surface.psm has no facet_comp attribute") };
    if man.skin.cone_normal_mm > 0. {
        bail!("cone_normal_mm > 0 (regional cone normals) is not ported in P0");
    }
    let region = field::Region { surface, facet_comp, area: man.components.iter().map(|c| c.area).collect() };
    for &c in &man.comps {
        if c < 0 || c as usize >= man.components.len() || !man.components[c as usize].ok {
            bail!("component {c} is not cuttable (BadComponent)");
        }
    }
    let load_s = t_proc.elapsed().as_secs_f64();
    let t0 = Instant::now();
    // --claims-from <run>: that run's claim_K.psm (and complement flags) instead of computing them (diagnostics).
    let given = match &claims_from {
        Some(r) => {
            let res: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(dir.join(r).join("result.json"))?)?;
            let mut g = Vec::new();
            for k in 0..man.comps.len() {
                let (mut m, _) = psm::read_psm(&dir.join(r).join(format!("claim_{k}.psm")))?;
                // PSW_SHUFFLE_CLAIMS=<seed>: the same triangles in another order (Manifold's order sensitivity).
                if let Ok(seed) = std::env::var("PSW_SHUFFLE_CLAIMS") {
                    let mut s: u64 = seed.parse().unwrap_or(1);
                    for i in (1..m.t.len()).rev() {
                        s = s.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
                        m.t.swap(i, ((s >> 33) as usize) % (i + 1));
                    }
                }
                let pc = &res["per_comp"][k];
                let c = pc["claim_complement"].as_bool().or(pc["complement"].as_bool()).unwrap_or(false);
                g.push((m, c));
            }
            Some(g)
        }
        None => None,
    };
    let mp = split::assign_nearest_multi_with(&part, &region, &man.comps, &man.skin, keep_claims, face_id, given);
    let engine_s = t0.elapsed().as_secs_f64();
    let peak = peak_rss_mb();

    let out = dir.join(&out_name);
    std::fs::create_dir_all(&out)?;
    let t_w = Instant::now();
    let mut contract: Vec<serde_json::Value> = Vec::new();
    let mut check = |name: &str, m: &vec::Mesh| {
        let (open, many, degen) = m.closed_by_index();
        contract.push(json!({ "mesh": name, "open_half_edges": open, "repeated_half_edges": many, "degenerate": degen, "ok": open == 0 && many == 0 && degen == 0 }));
    };
    for (k, p) in mp.pieces.iter().enumerate() {
        psm::write_psm(&out.join(format!("piece_{k}.psm")), &p.mesh, Some(&p.attr))?;
        check(&format!("piece_{k}"), &p.mesh);
    }
    if let Some(b) = &mp.body {
        psm::write_psm(&out.join("body.psm"), &b.mesh, Some(&b.attr))?;
        check("body", &b.mesh);
    }
    for (i, l) in mp.loose.iter().enumerate() {
        psm::write_psm(&out.join(format!("loose_{i}.psm")), &l.mesh, Some(&l.attr))?;
        check(&format!("loose_{i}"), &l.mesh);
    }
    for (k, c) in mp.claim_meshes.iter().enumerate() {
        psm::write_psm(&out.join(format!("claim_{k}.psm")), &c.mesh, None)?;
    }
    let write_s = t_w.elapsed().as_secs_f64();
    let per: Vec<serde_json::Value> = (0..mp.times.len())
        .map(|k| {
            let c = &mp.claims[k];
            json!({ "field": mp.times[k].field, "mesh": mp.times[k].mesh, "smooth_import": mp.times[k].smooth_import, "cut": mp.times[k].cut,
                    "voxel": c.voxel, "near_skin_voxel": c.near_skin_voxel, "complement": c.complement, "cells": c.cells,
                    "samples": c.samples, "queries": c.queries, "triangles": c.triangles, "simplified": c.simplified, "closure": c.closure })
        })
        .collect();
    let (err_name, err_detail) = mp.error.clone().unwrap_or(("None", String::new()));
    let r = json!({
        "engine": "rust",
        "engine_version": ENGINE_VERSION,
        "threads": rayon::current_num_threads(),
        "error_name": err_name,
        "error_detail": err_detail,
        "bad_index": mp.bad_index,
        "engine_s": engine_s,
        "load_s": load_s,
        "write_s": write_s,
        "peak_rss_mb": peak,
        "source_volume": mp.source_volume,
        "body_volume": mp.body_volume,
        "loose_volume": mp.loose_volume,
        "piece_volume": mp.piece_volume,
        "returned_components": mp.returned_components,
        "specks": mp.specks,
        "warnings": mp.warnings,
        "times_total": mp.total,
        "per_comp": per,
        "pieces": mp.pieces.len(),
        "loose": mp.loose.len(),
        "provenance_face_id": mp.provenance_face_id,
        "output_contract": contract,
        "process_s": t_proc.elapsed().as_secs_f64(),
    });
    std::fs::write(out.join("result.json"), serde_json::to_string_pretty(&r)?)?;
    eprintln!(
        "{}: {} engine {:.2} s (repair {:.2}, field {:.2}, mesh {:.2}, smooth {:.2}, booleans {:.2}, export {:.2}), peak {:.0} MB, {} pieces, {} loose",
        man.name, err_name, engine_s, mp.total.repair, mp.total.field, mp.total.mesh, mp.total.smooth, mp.total.cut, mp.total.export, peak,
        mp.pieces.len(), mp.loose.len()
    );
    if mp.error.is_some() {
        std::process::exit(2);
    }
    Ok(())
}

fn main() -> Result<()> {
    if let Ok(t) = std::env::var("PSW_BVH_TIES") {
        paint_split_worker::bvh::TIE_MODE.store(t.parse().unwrap_or(0), std::sync::atomic::Ordering::Relaxed);
    }
    let args: Vec<String> = std::env::args().collect();
    match args.get(1).map(|s| s.as_str()) {
        Some("version") => {
            println!(
                "{}",
                json!({ "protocol": PROTOCOL, "engine_version": ENGINE_VERSION, "features": ["nearest_skin", "cone_gate", "complement", "exclude"] })
            );
            Ok(())
        }
        Some("run") => {
            let Some(dir) = args.get(2) else {
                bail!("usage: paint_split_worker run <fixture_dir> [--out name] [--threads n] [--no-claims] [--face-id] [--claims-from <run>]")
            };
            let mut out = "rust".to_string();
            let mut claims = true;
            let mut face_id = false;
            let mut claims_from: Option<String> = None;
            let mut i = 3;
            while i < args.len() {
                match args[i].as_str() {
                    "--out" => {
                        out = args[i + 1].clone();
                        i += 1;
                    }
                    "--threads" => {
                        let n: usize = args[i + 1].parse()?;
                        rayon::ThreadPoolBuilder::new().num_threads(n).build_global()?;
                        i += 1;
                    }
                    "--no-claims" => claims = false,
                    "--face-id" => face_id = true,
                    "--claims-from" => {
                        claims_from = Some(args[i + 1].clone());
                        i += 1;
                    }
                    a => bail!("unknown argument {a}"),
                }
                i += 1;
            }
            run(PathBuf::from(dir), out, claims, face_id, claims_from)
        }
        _ => bail!("usage: paint_split_worker run <fixture_dir> | version"),
    }
}
