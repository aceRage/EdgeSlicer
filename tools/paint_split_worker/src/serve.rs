// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! `serve`: one long-lived session per Paint Split gizmo (design 1.2-1.5, D7, D8). Control is JSON Lines on
//! stdin/stdout (one object per line, UTF-8); stderr is log text. Meshes travel as .psm files in the session directory
//! (`serve --dir <dir>`); every file name in a message is relative to it.
//!
//! Client -> worker:
//!   hello      {protocol, client_version, max_threads, memory_mode}
//!   load_part  {part_id, mesh, surface, components: [{area, ok}]}           -> loaded {part_id, repaired, faces}
//!   claims     {generation, part_id, comps, skin, out}                      -> claims_result {generation, claims: [{file, complement, stats}]}
//!   split      {generation, part_id, comps, skin, out, given: [null | {file, complement}]}
//!                                                                           -> split_result {generation, pieces, body, loose, ...}
//!   cancel     {generation}     the running request stops at its next stage boundary and answers error Canceled
//!   bye        {}               exit 0 once the running request (if any) has ended
//! Worker -> client:
//!   hello      {protocol, engine_version, build, features, threads}
//!   progress   {generation, stage, index, fraction}   at least every second while a request runs (the heartbeat)
//!   error      {generation, code, bad_index, detail}  code: a PaintSplitError name (a refusal), or Canceled,
//!                                                     Unsupported, BadRequest, Busy, Internal (the client falls back)
//!
//! Test faults (`PSW_FAULT`, design 4.2 failure paths): protocol (hello answers protocol 999), crash (abort mid
//! request), hang (no heartbeat, never answers), panic, badout (piece 0 loses a triangle: an output contract
//! violation), slow=<s> (heartbeats for s seconds first). `PSW_FAULT_ON` = split (default), claims or any.
use crate::field::{nearest_cutter, PreparedPart, Region};
use crate::psm::{self, Component, Skin};
use crate::split::{assign_nearest_multi_given, pass_params};
use crate::vec::Mesh;
use crate::{bvh::Bvh, cancel, progress, repair};
use anyhow::{anyhow, bail, Context, Result};
use rayon::prelude::*;
use serde_json::{json, Value};
use std::io::{BufRead, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

pub const PROTOCOL: u32 = 1;
pub const ENGINE_VERSION: u32 = 3; // the integer paint_split_claim_key hashes (R3)
pub const FEATURES: [&str; 6] = ["nearest_skin", "cone_gate", "complement", "exclude", "repair", "given_claims"];

pub type Out = Arc<Mutex<Box<dyn Write + Send>>>;

fn send(out: &Out, v: Value) {
    if let Ok(mut w) = out.lock() {
        let _ = writeln!(w, "{v}");
        let _ = w.flush();
    }
}

fn error(out: &Out, generation: u64, code: &str, bad_index: i64, detail: &str) {
    send(out, json!({ "type": "error", "generation": generation, "code": code, "bad_index": bad_index, "detail": detail }));
}

#[derive(Clone, Debug, PartialEq)]
enum Fault {
    None,
    Protocol,
    Crash,
    Hang,
    Panic,
    BadOut,
    Slow(f64),
}

fn parse_fault(f: &str) -> Fault {
    match f {
        "" => Fault::None,
        "protocol" => Fault::Protocol,
        "crash" => Fault::Crash,
        "hang" => Fault::Hang,
        "panic" => Fault::Panic,
        "badout" => Fault::BadOut,
        s if s.starts_with("slow=") => Fault::Slow(s[5..].parse().unwrap_or(5.)),
        _ => Fault::None,
    }
}

/// The part and region of the session (design 1.2: kept between requests). The part is repaired once, here.
pub struct Loaded {
    pub part_id: String,
    mesh_file: String,
    pub part: Arc<Mesh>,
    pub repair: repair::RepairStats,
    pub region: Region,
    pub components: Vec<Component>,
}

fn read_skin(req: &Value) -> Result<Skin> {
    let s = req.get("skin").ok_or_else(|| anyhow!("no skin"))?;
    Ok(serde_json::from_value(s.clone())?)
}

fn read_comps(req: &Value) -> Result<Vec<i32>> {
    let c = req.get("comps").and_then(|c| c.as_array()).ok_or_else(|| anyhow!("no comps"))?;
    c.iter().map(|x| x.as_i64().map(|v| v as i32).ok_or_else(|| anyhow!("bad comp"))).collect()
}

fn rel(dir: &Path, name: &str) -> Result<PathBuf> {
    if name.is_empty() || name.contains("..") {
        bail!("bad file name {name:?}");
    }
    Ok(dir.join(name))
}

pub struct Server {
    dir: PathBuf,
    out: Out,
    loaded: Option<Arc<Loaded>>,
    busy: Arc<AtomicBool>,
    current: Arc<AtomicU64>,
    job: Option<JoinHandle<()>>,
    fault: Fault,
    fault_on: String,
}

impl Server {
    /// The faults come from PSW_FAULT / PSW_FAULT_ON.
    pub fn new(dir: PathBuf, out: Out) -> Server {
        let f = std::env::var("PSW_FAULT").unwrap_or_default();
        let on = std::env::var("PSW_FAULT_ON").unwrap_or_else(|_| "split".into());
        Server::with_fault(dir, out, &f, &on)
    }

    /// `fault`: as PSW_FAULT ("" = none); `fault_on`: split, claims or any.
    pub fn with_fault(dir: PathBuf, out: Out, fault: &str, fault_on: &str) -> Server {
        let (fault, fault_on) = (parse_fault(fault), fault_on.to_string());
        Server {
            dir,
            out,
            loaded: None,
            busy: Arc::new(AtomicBool::new(false)),
            current: Arc::new(AtomicU64::new(0)),
            job: None,
            fault,
            fault_on,
        }
    }

    fn join(&mut self) {
        if let Some(j) = self.job.take() {
            let _ = j.join();
        }
    }

    fn load(&mut self, req: &Value) -> Result<Value> {
        let part_id = req["part_id"].as_str().ok_or_else(|| anyhow!("no part_id"))?.to_string();
        let mesh_file = req["mesh"].as_str().ok_or_else(|| anyhow!("no mesh"))?.to_string();
        let surface_file = req["surface"].as_str().ok_or_else(|| anyhow!("no surface"))?.to_string();
        let components: Vec<Component> = serde_json::from_value(req["components"].clone()).context("components")?;
        let prev = self.loaded.take();
        // The part file is re-read only when it changed (the region changes with every stroke, the part does not).
        let (part, rst) = match &prev {
            Some(p) if p.mesh_file == mesh_file => (p.part.clone(), p.repair.clone()),
            _ => {
                drop(prev);
                let (m, _) = psm::read_psm(&rel(&self.dir, &mesh_file)?)?;
                let (fixed, st) = repair::repair(&m);
                (Arc::new(fixed.unwrap_or(m)), st)
            }
        };
        let (surface, fc) = psm::read_psm(&rel(&self.dir, &surface_file)?)?;
        let facet_comp = fc.ok_or_else(|| anyhow!("the surface has no facet_comp attribute"))?;
        if facet_comp.len() != surface.t.len() {
            bail!("facet_comp size");
        }
        let region = Region { surface, facet_comp, area: components.iter().map(|c| c.area).collect() };
        let faces = part.t.len();
        let repaired = rst.needed;
        let ok = rst.ok;
        self.loaded = Some(Arc::new(Loaded { part_id: part_id.clone(), mesh_file, part, repair: rst, region, components }));
        Ok(json!({ "type": "loaded", "part_id": part_id, "repaired": repaired, "repair_ok": ok, "faces": faces }))
    }

    /// Handles one line; false = leave the loop.
    pub fn handle(&mut self, line: &str) -> bool {
        let line = line.trim();
        if line.is_empty() {
            return true;
        }
        let req: Value = match serde_json::from_str(line) {
            Ok(v) => v,
            Err(e) => {
                error(&self.out, 0, "BadRequest", -1, &format!("not JSON: {e}"));
                return true;
            }
        };
        let generation = req["generation"].as_u64().unwrap_or(0);
        match req["type"].as_str().unwrap_or("") {
            "hello" => {
                let protocol = req["protocol"].as_u64().unwrap_or(0);
                let threads = req["max_threads"].as_u64().unwrap_or(0) as usize;
                if threads > 0 {
                    let _ = rayon::ThreadPoolBuilder::new().num_threads(threads).build_global();
                }
                let p = if self.fault == Fault::Protocol { 999 } else { PROTOCOL };
                send(
                    &self.out,
                    json!({ "type": "hello", "protocol": p, "engine_version": ENGINE_VERSION, "build": env!("CARGO_PKG_VERSION"),
                            "features": FEATURES, "threads": rayon::current_num_threads(), "client_protocol": protocol }),
                );
            }
            "load_part" => {
                if self.busy.load(Ordering::SeqCst) {
                    error(&self.out, generation, "Busy", -1, "a request is running");
                    return true;
                }
                self.join();
                match self.load(&req) {
                    Ok(v) => send(&self.out, v),
                    Err(e) => error(&self.out, generation, "BadRequest", -1, &format!("load_part: {e:#}")),
                }
            }
            t @ ("claims" | "split") => {
                if self.busy.load(Ordering::SeqCst) {
                    error(&self.out, generation, "Busy", -1, "a request is running");
                    return true;
                }
                self.join();
                let Some(loaded) = self.loaded.clone() else {
                    error(&self.out, generation, "BadRequest", -1, "no part loaded");
                    return true;
                };
                if req["part_id"].as_str() != Some(loaded.part_id.as_str()) {
                    error(&self.out, generation, "BadRequest", -1, "part_id is not the loaded part");
                    return true;
                }
                cancel::clear();
                progress::set("start", -1, 0.);
                self.busy.store(true, Ordering::SeqCst);
                self.current.store(generation, Ordering::SeqCst);
                let fault = if self.fault_on == "any" || self.fault_on == t { self.fault.clone() } else { Fault::None };
                let (out, busy, dir, is_split) = (self.out.clone(), self.busy.clone(), self.dir.clone(), t == "split");
                self.job = Some(std::thread::spawn(move || {
                    run_request(&out, &dir, &loaded, &req, generation, is_split, fault, &busy);
                }));
            }
            "cancel" => {
                if self.busy.load(Ordering::SeqCst) && self.current.load(Ordering::SeqCst) == generation {
                    cancel::set();
                }
            }
            "bye" => {
                self.join();
                return false;
            }
            other => error(&self.out, generation, "BadRequest", -1, &format!("unknown message {other:?}")),
        }
        true
    }

    /// End of input (the client went away): stop the running request and leave.
    pub fn eof(&mut self) {
        cancel::set();
        self.join();
    }
}

/// The session loop; returns the exit code.
pub fn serve<R: BufRead>(input: R, out: Out, dir: PathBuf) -> i32 {
    let mut s = Server::new(dir, out);
    for line in input.lines() {
        match line {
            Ok(l) => {
                if !s.handle(&l) {
                    return 0;
                }
            }
            Err(_) => break,
        }
    }
    s.eof();
    0
}

/// The answer is held back until `busy` is clear: the client sends its next request as soon as it reads the answer, and
/// that request must not find the worker still busy.
struct Held(Arc<Mutex<Vec<u8>>>);
impl Write for Held {
    fn write(&mut self, b: &[u8]) -> std::io::Result<usize> {
        self.0.lock().map_err(|_| std::io::Error::other("poisoned"))?.extend_from_slice(b);
        Ok(b.len())
    }
    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

#[allow(clippy::too_many_arguments)]
fn run_request(real_out: &Out, dir: &Path, loaded: &Loaded, req: &Value, generation: u64, is_split: bool, fault: Fault, busy: &AtomicBool) {
    let held = Arc::new(Mutex::new(Vec::new()));
    let answer: Out = Arc::new(Mutex::new(Box::new(Held(held.clone()))));
    run_request_to(real_out, &answer, dir, loaded, req, generation, is_split, fault);
    progress::set("idle", -1, 0.);
    busy.store(false, Ordering::SeqCst);
    let bytes: Vec<u8> = held.lock().map(|b| b.clone()).unwrap_or_default();
    if let Ok(mut w) = real_out.lock() {
        let _ = w.write_all(&bytes);
        let _ = w.flush();
    }
}

#[allow(clippy::too_many_arguments)]
fn run_request_to(beat: &Out, out: &Out, dir: &Path, loaded: &Loaded, req: &Value, generation: u64, is_split: bool, fault: Fault) {
    let done = AtomicBool::new(false);
    std::thread::scope(|sc| {
        if fault != Fault::Hang {
            sc.spawn(|| {
                // The heartbeat: every second while the request runs (the client gives up after 30 s of silence).
                let mut ticks = 0u32;
                while !done.load(Ordering::SeqCst) {
                    std::thread::sleep(Duration::from_millis(50));
                    ticks += 1;
                    if ticks % 20 == 0 && !done.load(Ordering::SeqCst) {
                        let (stage, index, fraction) = progress::get();
                        send(
                            beat,
                            json!({ "type": "progress", "generation": generation, "stage": stage, "index": index, "fraction": fraction }),
                        );
                    }
                }
            });
        }
        match &fault {
            Fault::Hang => loop {
                std::thread::sleep(Duration::from_secs(3600));
            },
            Fault::Crash => {
                std::thread::sleep(Duration::from_millis(300));
                eprintln!("edgeslicer-paint-split: PSW_FAULT=crash");
                std::process::abort();
            }
            Fault::Slow(s) => {
                let t0 = std::time::Instant::now();
                while t0.elapsed().as_secs_f64() < *s && !cancel::requested() {
                    std::thread::sleep(Duration::from_millis(20));
                }
            }
            _ => {}
        }
        let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            if fault == Fault::Panic {
                panic!("PSW_FAULT=panic");
            }
            if is_split {
                do_split(out, dir, loaded, req, generation, fault == Fault::BadOut)
            } else {
                do_claims(out, dir, loaded, req, generation)
            }
        }));
        done.store(true, Ordering::SeqCst);
        match r {
            Ok(Ok(())) => {}
            Ok(Err(e)) => error(out, generation, "BadRequest", -1, &format!("{e:#}")),
            Err(p) => {
                let msg =
                    p.downcast_ref::<&str>().map(|s| s.to_string()).or_else(|| p.downcast_ref::<String>().cloned()).unwrap_or_default();
                error(out, generation, "Internal", -1, &format!("panic: {msg}"));
            }
        }
    });
}

/// Requests the worker cannot serve yet go back to the built-in engine (not a refusal: the C++ engine can do them).
fn unsupported(req: &Value, skin: &Skin) -> Option<&'static str> {
    if req["skin"]["dense"].as_bool().unwrap_or(false) {
        return Some("the dense (OpenVDB) engine");
    }
    if skin.cone_normal_mm > 0. {
        return Some("regional cone normals (cone_normal_mm > 0)");
    }
    None
}

fn check_comps(out: &Out, generation: u64, loaded: &Loaded, comps: &[i32]) -> bool {
    if comps.is_empty() {
        error(out, generation, "EmptyMask", -1, "");
        return false;
    }
    for (k, &c) in comps.iter().enumerate() {
        if c < 0 || c as usize >= loaded.components.len() || !loaded.components[c as usize].ok {
            error(out, generation, "BadComponent", k as i64, &format!("component {c}"));
            return false;
        }
    }
    if !loaded.repair.ok {
        error(out, generation, "RepairFailed", -1, &format!("{:?}", loaded.repair));
        return false;
    }
    true
}

fn out_dir(dir: &Path, req: &Value) -> Result<(PathBuf, String)> {
    let name = req["out"].as_str().ok_or_else(|| anyhow!("no out"))?.to_string();
    let p = rel(dir, &name)?;
    std::fs::create_dir_all(&p)?;
    Ok((p, name))
}

fn do_claims(out: &Out, dir: &Path, loaded: &Loaded, req: &Value, generation: u64) -> Result<()> {
    let skin = read_skin(req)?;
    let comps = read_comps(req)?;
    if let Some(why) = unsupported(req, &skin) {
        error(out, generation, "Unsupported", -1, why);
        return Ok(());
    }
    if !check_comps(out, generation, loaded, &comps) {
        return Ok(());
    }
    let (od, name) = out_dir(dir, req)?;
    progress::set("field", -1, 0.);
    let tree = Bvh::new(&loaded.part.v, &loaded.part.t);
    let part = PreparedPart { mesh: &loaded.part, tree: &tree, outside: Mutex::new(vec![]) };
    let claims: Vec<_> =
        (0..comps.len()).into_par_iter().map(|k| nearest_cutter(&part, &loaded.region, comps[k], &pass_params(&skin, &comps, k))).collect();
    if cancel::requested() {
        error(out, generation, "Canceled", -1, "");
        return Ok(());
    }
    progress::set("export", -1, 1.);
    let mut list = Vec::new();
    for (k, c) in claims.iter().enumerate() {
        let f = format!("claim_{k}.psm");
        psm::write_psm(&od.join(&f), &c.mesh, None)?;
        list.push(json!({ "file": format!("{name}/{f}"), "complement": c.complement, "stats": c.stats }));
    }
    send(out, json!({ "type": "claims_result", "generation": generation, "claims": list, "peak_rss_mb": crate::sys::peak_rss_mb() }));
    Ok(())
}

fn do_split(out: &Out, dir: &Path, loaded: &Loaded, req: &Value, generation: u64, bad_out: bool) -> Result<()> {
    let skin = read_skin(req)?;
    let comps = read_comps(req)?;
    if let Some(why) = unsupported(req, &skin) {
        error(out, generation, "Unsupported", -1, why);
        return Ok(());
    }
    if !check_comps(out, generation, loaded, &comps) {
        return Ok(());
    }
    // Show cut's claims, where the client still has them (it checked their keys).
    let mut given: Vec<Option<(Mesh, bool)>> = Vec::with_capacity(comps.len());
    if let Some(g) = req["given"].as_array() {
        for x in g {
            if x.is_null() {
                given.push(None);
            } else {
                let f = x["file"].as_str().ok_or_else(|| anyhow!("given without file"))?;
                let (m, _) = psm::read_psm(&rel(dir, f)?)?;
                given.push(Some((m, x["complement"].as_bool().unwrap_or(false))));
            }
        }
    }
    let (od, name) = out_dir(dir, req)?;
    let mp = assign_nearest_multi_given(&loaded.part, &loaded.region, &comps, &skin, false, false, Some(given));
    if let Some((code, detail)) = &mp.error {
        error(out, generation, code, mp.bad_index as i64, detail);
        return Ok(());
    }
    progress::set("export", -1, 1.);
    let mut pieces = Vec::new();
    for (k, p) in mp.pieces.iter().enumerate() {
        let f = format!("piece_{k}.psm");
        if bad_out && k == 0 {
            let mut m = p.mesh.clone();
            m.t.pop();
            psm::write_psm(&od.join(&f), &m, Some(&p.attr[..m.t.len()]))?;
        } else {
            psm::write_psm(&od.join(&f), &p.mesh, Some(&p.attr))?;
        }
        pieces.push(format!("{name}/{f}"));
    }
    let body = match &mp.body {
        Some(b) => {
            psm::write_psm(&od.join("body.psm"), &b.mesh, Some(&b.attr))?;
            format!("{name}/body.psm")
        }
        None => bail!("no body"),
    };
    let mut loose = Vec::new();
    for (i, l) in mp.loose.iter().enumerate() {
        let f = format!("loose_{i}.psm");
        psm::write_psm(&od.join(&f), &l.mesh, Some(&l.attr))?;
        loose.push(format!("{name}/{f}"));
    }
    let mut warnings: Vec<&str> = mp.warnings.clone();
    if loaded.repair.needed && !warnings.contains(&"Repaired") {
        warnings.push("Repaired");
    }
    let per: Vec<Value> =
        mp.times.iter().map(|t| json!({ "field": t.field, "mesh": t.mesh, "smooth": t.smooth_import, "cut": t.cut })).collect();
    let t = &mp.total;
    send(
        out,
        json!({
            "type": "split_result",
            "generation": generation,
            "pieces": pieces,
            "body": body,
            "loose": loose,
            "piece_volume": mp.piece_volume,
            "body_volume": mp.body_volume,
            "loose_volume": mp.loose_volume,
            "source_volume": mp.source_volume,
            "returned_components": mp.returned_components,
            "specks": mp.specks,
            "claims_reused": mp.claims_reused,
            "warnings": warnings,
            "times": per,
            "total": { "repair": t.repair, "field": t.field, "mesh": t.mesh, "smooth": t.smooth, "cut": t.cut + t.export },
            "claims": mp.claims,
            "peak_rss_mb": crate::sys::peak_rss_mb(),
        }),
    );
    Ok(())
}
