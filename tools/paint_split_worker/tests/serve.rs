// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The `serve` protocol (design 1.3-1.5) end to end on a synthetic sphere: the handshake, load_part, claims, split
//! (and split with Show cut's claims given), cancel, refusals against fallbacks (Unsupported, BadRequest), repair
//! on load, and that `serve` gives the very bytes the P0 engine gives (the pieces of `run`).
//!
//! The cancel flag is process-wide (one request at a time in a worker), so these cases take a lock and run one by one.
use paint_split_worker::field::{uv_sphere, Region};
use paint_split_worker::psm::{self, Skin};
use paint_split_worker::serve::{Out, Server, PROTOCOL};
use paint_split_worker::split::assign_nearest_multi;
use paint_split_worker::vec::Mesh;
use serde_json::{json, Value};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};

static SERIAL: Mutex<()> = Mutex::new(());

#[derive(Clone, Default)]
struct Buf(Arc<Mutex<Vec<u8>>>);
impl Write for Buf {
    fn write(&mut self, b: &[u8]) -> std::io::Result<usize> {
        self.0.lock().unwrap().extend_from_slice(b);
        Ok(b.len())
    }
    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}
impl Buf {
    fn messages(&self) -> Vec<Value> {
        let s = String::from_utf8(self.0.lock().unwrap().clone()).unwrap();
        s.lines().map(|l| serde_json::from_str(l).unwrap()).collect()
    }
    fn last(&self, ty: &str) -> Option<Value> {
        self.messages().into_iter().rev().find(|m| m["type"] == ty)
    }
}

fn skin() -> Skin {
    Skin {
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
    }
}

/// A sphere with a cap (component 0) and an equator band (component 1), as one_pass.rs.
fn fixture() -> (Mesh, Region) {
    let sp = uv_sphere(10., 64, 32);
    let facet_comp: Vec<i32> = (0..sp.t.len())
        .map(|f| {
            let z = sp.centroid(f).z;
            if z > 6. {
                0
            } else if z.abs() < 1.5 {
                1
            } else {
                -1
            }
        })
        .collect();
    let mut area = vec![0.; 2];
    for f in 0..sp.t.len() {
        if facet_comp[f] >= 0 {
            area[facet_comp[f] as usize] += sp.area(f);
        }
    }
    let region = Region { surface: sp.clone(), facet_comp, area };
    (sp, region)
}

fn session_dir(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("psw_serve_test_{}_{name}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn write_fixture(dir: &Path, part: &Mesh, region: &Region) -> Value {
    psm::write_psm(&dir.join("part.psm"), part, None).unwrap();
    psm::write_psm(&dir.join("surface.psm"), &region.surface, Some(&region.facet_comp)).unwrap();
    json!({ "type": "load_part", "part_id": "p1", "mesh": "part.psm", "surface": "surface.psm",
            "components": region.area.iter().map(|a| json!({ "area": a, "ok": true })).collect::<Vec<_>>() })
}

fn server(dir: &Path, fault: &str) -> (Server, Buf) {
    let buf = Buf::default();
    let out: Out = Arc::new(Mutex::new(Box::new(buf.clone())));
    (Server::with_fault(dir.to_path_buf(), out, fault, "split"), buf)
}

fn wait_idle(s: &mut Server) {
    // `bye` joins the running request; a fresh hello afterwards is harmless. Here: a load_part would answer Busy, so
    // join through a no-op: send bye and keep using the server (handle() returns false but the state stays).
    let _ = s.handle(r#"{"type":"bye"}"#);
}

#[test]
fn handshake_and_bad_requests() {
    let _g = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let dir = session_dir("hello");
    let (mut s, buf) = server(&dir, "");
    assert!(s.handle(&json!({ "type": "hello", "protocol": PROTOCOL, "client_version": "test", "max_threads": 0 }).to_string()));
    let h = buf.last("hello").unwrap();
    assert_eq!(h["protocol"], PROTOCOL);
    assert_eq!(h["engine_version"], 3);
    assert!(h["features"].as_array().unwrap().iter().any(|f| f == "nearest_skin"));
    // Not JSON, an unknown message, a request before load_part: BadRequest (the client falls back on these).
    s.handle("{nope");
    assert_eq!(buf.last("error").unwrap()["code"], "BadRequest");
    s.handle(r#"{"type":"frobnicate"}"#);
    assert_eq!(buf.last("error").unwrap()["code"], "BadRequest");
    s.handle(&json!({ "type": "split", "generation": 4, "part_id": "p1", "comps": [0], "skin": skin(), "out": "s4" }).to_string());
    let e = buf.last("error").unwrap();
    assert_eq!(e["code"], "BadRequest");
    assert_eq!(e["generation"], 4);
    assert!(!s.handle(r#"{"type":"bye"}"#));
    // The protocol fault answers a protocol the client refuses.
    let (mut s2, buf2) = server(&dir, "protocol");
    s2.handle(&json!({ "type": "hello", "protocol": PROTOCOL }).to_string());
    assert_eq!(buf2.last("hello").unwrap()["protocol"], 999);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn split_matches_the_p0_engine_bit_for_bit() {
    let _g = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let (part, region) = fixture();
    let dir = session_dir("split");
    let (mut s, buf) = server(&dir, "");
    s.handle(&json!({ "type": "hello", "protocol": PROTOCOL }).to_string());
    s.handle(&write_fixture(&dir, &part, &region).to_string());
    let l = buf.last("loaded").unwrap();
    assert_eq!(l["repaired"], false);
    s.handle(&json!({ "type": "split", "generation": 7, "part_id": "p1", "comps": [0, 1], "skin": skin(), "out": "split_7" }).to_string());
    wait_idle(&mut s);
    let r = buf.last("split_result").unwrap_or_else(|| panic!("no split_result: {:?}", buf.messages()));
    assert_eq!(r["generation"], 7);
    assert_eq!(r["pieces"].as_array().unwrap().len(), 2);

    // The P0 engine, called directly (what `run` writes).
    let mp = assign_nearest_multi(&part, &region, &[0, 1], &skin(), false, false);
    assert!(mp.error.is_none());
    let direct = dir.join("direct");
    std::fs::create_dir_all(&direct).unwrap();
    for (k, p) in mp.pieces.iter().enumerate() {
        psm::write_psm(&direct.join(format!("piece_{k}.psm")), &p.mesh, Some(&p.attr)).unwrap();
    }
    let b = mp.body.as_ref().unwrap();
    psm::write_psm(&direct.join("body.psm"), &b.mesh, Some(&b.attr)).unwrap();
    for k in 0..2 {
        let a = std::fs::read(dir.join(r["pieces"][k].as_str().unwrap())).unwrap();
        let d = std::fs::read(direct.join(format!("piece_{k}.psm"))).unwrap();
        assert!(a == d, "piece {k} differs from the P0 engine");
    }
    assert!(std::fs::read(dir.join(r["body"].as_str().unwrap())).unwrap() == std::fs::read(direct.join("body.psm")).unwrap());
    assert_eq!(r["loose"].as_array().unwrap().len(), mp.loose.len());
    // The volumes add up (O3) and every result is closed by its indices (the output contract).
    let total = r["body_volume"].as_f64().unwrap()
        + r["loose_volume"].as_f64().unwrap()
        + r["piece_volume"].as_array().unwrap().iter().map(|v| v.as_f64().unwrap()).sum::<f64>();
    let src = r["source_volume"].as_f64().unwrap();
    assert!((total - src).abs() <= 1e-5 * src + 0.1, "{total} vs {src}");
    for f in r["pieces"].as_array().unwrap().iter().chain(std::iter::once(&r["body"])) {
        let (m, attr) = psm::read_psm(&dir.join(f.as_str().unwrap())).unwrap();
        assert_eq!(m.closed_by_index(), (0, 0, 0));
        let attr = attr.unwrap();
        assert!(attr.iter().any(|&a| a >= 0) && attr.iter().any(|&a| a < 0), "skin and cut faces");
    }

    // Show cut's claims through `claims`, then given back to `split`: the same pieces, claims reused.
    s.handle(
        &json!({ "type": "claims", "generation": 8, "part_id": "p1", "comps": [0, 1], "skin": skin(), "out": "claims_8" }).to_string(),
    );
    wait_idle(&mut s);
    let c = buf.last("claims_result").unwrap();
    let given: Vec<Value> =
        c["claims"].as_array().unwrap().iter().map(|x| json!({ "file": x["file"], "complement": x["complement"] })).collect();
    assert_eq!(given.len(), 2);
    s.handle(
        &json!({ "type": "split", "generation": 9, "part_id": "p1", "comps": [0, 1], "skin": skin(), "out": "split_9", "given": given })
            .to_string(),
    );
    wait_idle(&mut s);
    let r9 = buf.last("split_result").unwrap();
    assert_eq!(r9["generation"], 9);
    assert_eq!(r9["claims_reused"], 2);
    for k in 0..2 {
        let a = std::fs::read(dir.join(r9["pieces"][k].as_str().unwrap())).unwrap();
        let d = std::fs::read(direct.join(format!("piece_{k}.psm"))).unwrap();
        assert!(a == d, "piece {k} with given claims differs");
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn cancel_unsupported_refusal_and_repair() {
    let _g = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let (part, region) = fixture();
    let dir = session_dir("cancel");
    // slow=3: the request heartbeats for 3 s before it computes, so the cancel lands mid-request.
    let (mut s, buf) = server(&dir, "slow=3");
    s.handle(&json!({ "type": "hello", "protocol": PROTOCOL }).to_string());
    s.handle(&write_fixture(&dir, &part, &region).to_string());
    let t0 = std::time::Instant::now();
    s.handle(&json!({ "type": "split", "generation": 11, "part_id": "p1", "comps": [0, 1], "skin": skin(), "out": "s11" }).to_string());
    std::thread::sleep(std::time::Duration::from_millis(1200));
    // A second request while busy is refused with Busy.
    s.handle(&json!({ "type": "split", "generation": 12, "part_id": "p1", "comps": [0], "skin": skin(), "out": "s12" }).to_string());
    assert_eq!(buf.last("error").unwrap()["code"], "Busy");
    s.handle(r#"{"type":"cancel","generation":11}"#);
    wait_idle(&mut s);
    assert!(t0.elapsed().as_secs_f64() < 2.9, "cancel took {:?}", t0.elapsed());
    let e = buf.last("error").unwrap();
    assert_eq!(e["code"], "Canceled");
    assert_eq!(e["generation"], 11);
    assert!(buf.messages().iter().any(|m| m["type"] == "progress" && m["generation"] == 11), "a heartbeat while busy");

    // Regional cone normals are not ported: Unsupported (the client falls back), never a refusal.
    let (mut s, buf) = server(&dir, "");
    s.handle(&write_fixture(&dir, &part, &region).to_string());
    let mut sk = skin();
    sk.cone_normal_mm = 1.;
    s.handle(&json!({ "type": "split", "generation": 13, "part_id": "p1", "comps": [0], "skin": sk, "out": "s13" }).to_string());
    wait_idle(&mut s);
    assert_eq!(buf.last("error").unwrap()["code"], "Unsupported");
    // A component out of range is the engine's own refusal.
    s.handle(&json!({ "type": "split", "generation": 14, "part_id": "p1", "comps": [5], "skin": skin(), "out": "s14" }).to_string());
    wait_idle(&mut s);
    assert_eq!(buf.last("error").unwrap()["code"], "BadComponent");

    // An open part is repaired on load (paint_split_repair), and its split says Repaired.
    let mut open = part.clone();
    let mut reg = region.clone_region();
    let drop = (0..open.t.len()).find(|&f| reg.facet_comp[f] < 0).unwrap();
    open.t.remove(drop);
    reg.surface.t.remove(drop);
    reg.facet_comp.remove(drop);
    let (mut s, buf) = server(&dir, "");
    s.handle(&write_fixture(&dir, &open, &reg).to_string());
    let l = buf.last("loaded").unwrap();
    assert_eq!(l["repaired"], true);
    assert_eq!(l["repair_ok"], true);
    s.handle(&json!({ "type": "split", "generation": 15, "part_id": "p1", "comps": [0], "skin": skin(), "out": "s15" }).to_string());
    wait_idle(&mut s);
    let r = buf.last("split_result").unwrap_or_else(|| panic!("{:?}", buf.messages()));
    assert!(r["warnings"].as_array().unwrap().iter().any(|w| w == "Repaired"));
    let _ = std::fs::remove_dir_all(&dir);
}

trait CloneRegion {
    fn clone_region(&self) -> Region;
}
impl CloneRegion for Region {
    fn clone_region(&self) -> Region {
        Region { surface: self.surface.clone(), facet_comp: self.facet_comp.clone(), area: self.area.clone() }
    }
}

#[test]
fn next_request_right_after_the_answer_is_not_busy() {
    let _g = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let (part, region) = fixture();
    let dir = session_dir("race");
    let (mut s, buf) = server(&dir, "");
    s.handle(&write_fixture(&dir, &part, &region).to_string());
    for g in 20..23u64 {
        // As the client does: the next request the moment the answer is read, without waiting for the worker.
        s.handle(
            &json!({ "type": "claims", "generation": g, "part_id": "p1", "comps": [0], "skin": skin(), "out": format!("c{g}") })
                .to_string(),
        );
        let t0 = std::time::Instant::now();
        while !buf.messages().iter().any(|m| m["generation"] == g && (m["type"] == "claims_result" || m["type"] == "error")) {
            assert!(t0.elapsed().as_secs() < 30);
            std::thread::sleep(std::time::Duration::from_millis(2));
        }
    }
    assert!(!buf.messages().iter().any(|m| m["type"] == "error"), "{:?}", buf.messages());
    wait_idle(&mut s);
    let _ = std::fs::remove_dir_all(&dir);
}
