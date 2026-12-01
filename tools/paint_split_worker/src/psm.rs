// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The .psm binary mesh (design 1.2) and the fixture manifest.
use crate::vec::Mesh;
use anyhow::{bail, Context, Result};
use serde::{Deserialize, Serialize};
use std::path::Path;

pub fn read_psm(path: &Path) -> Result<(Mesh, Option<Vec<i32>>)> {
    let buf = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
    if buf.len() < 24 || &buf[0..4] != b"PSM1" {
        bail!("{}: not a PSM1 file", path.display());
    }
    let n = buf.len();
    let stored = u32::from_le_bytes(buf[n - 4..].try_into().unwrap());
    if crc32fast::hash(&buf[..n - 4]) != stored {
        bail!("{}: crc mismatch (truncated?)", path.display());
    }
    let u = |o: usize| u32::from_le_bytes(buf[o..o + 4].try_into().unwrap());
    let (ver, nv, nf, flags) = (u(4), u(8) as usize, u(12) as usize, u(16));
    if ver != 1 {
        bail!("{}: version {ver}", path.display());
    }
    let need = 20 + nv * 12 + nf * 12 + if flags & 1 != 0 { nf * 4 } else { 0 } + 4;
    if need != n {
        bail!("{}: size {n}, expected {need}", path.display());
    }
    let f = |o: usize| f32::from_le_bytes(buf[o..o + 4].try_into().unwrap());
    let mut m = Mesh { v: Vec::with_capacity(nv), t: Vec::with_capacity(nf) };
    let mut o = 20;
    for _ in 0..nv {
        m.v.push([f(o), f(o + 4), f(o + 8)]);
        o += 12;
    }
    for _ in 0..nf {
        let t = [u(o), u(o + 4), u(o + 8)];
        if t.iter().any(|&i| i as usize >= nv) {
            bail!("{}: index out of range", path.display());
        }
        m.t.push(t);
        o += 12;
    }
    let attr = if flags & 1 != 0 {
        let mut a = Vec::with_capacity(nf);
        for _ in 0..nf {
            a.push(i32::from_le_bytes(buf[o..o + 4].try_into().unwrap()));
            o += 4;
        }
        Some(a)
    } else {
        None
    };
    Ok((m, attr))
}

pub fn write_psm(path: &Path, m: &Mesh, attr: Option<&[i32]>) -> Result<()> {
    let mut b: Vec<u8> = Vec::with_capacity(24 + m.v.len() * 12 + m.t.len() * 16);
    b.extend_from_slice(b"PSM1");
    for x in [1u32, m.v.len() as u32, m.t.len() as u32, attr.is_some() as u32] {
        b.extend_from_slice(&x.to_le_bytes());
    }
    for p in &m.v {
        for c in p {
            b.extend_from_slice(&c.to_le_bytes());
        }
    }
    for t in &m.t {
        for c in t {
            b.extend_from_slice(&c.to_le_bytes());
        }
    }
    if let Some(a) = attr {
        assert_eq!(a.len(), m.t.len());
        for x in a {
            b.extend_from_slice(&x.to_le_bytes());
        }
    }
    let c = crc32fast::hash(&b);
    b.extend_from_slice(&c.to_le_bytes());
    std::fs::write(path, b).with_context(|| format!("writing {}", path.display()))?;
    Ok(())
}

/// PaintSplitSkinParams (PaintSplit.hpp), every field but `cancel` / `exclude_components` / `dense` / `max_samples`.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct Skin {
    pub depth: f64,
    pub voxel: f64,
    pub smoothing: f64,
    pub max_cells: usize,
    pub skin_refine: i32,
    pub root_iterations: i32,
    pub allow_complement: bool,
    pub simplify: f64,
    pub skin_smoothing: f64,
    pub skin_pin: f64,
    pub skin_ramp: f64,
    pub skin_extra_passes: i32,
    pub cone_deg: f64,
    pub cone_normal_mm: f64,
    pub cone_ramp: f64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct Component {
    pub area: f64,
    pub ok: bool,
    #[serde(default)]
    pub loops: Vec<Vec<[f64; 3]>>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct Manifest {
    pub name: String,
    #[serde(default)]
    pub note: String,
    pub part: String,
    pub surface: String,
    #[serde(default)]
    pub part_repaired: bool,
    pub comps: Vec<i32>,
    pub skin: Skin,
    pub components: Vec<Component>,
}

pub fn read_manifest(dir: &Path) -> Result<Manifest> {
    let s = std::fs::read_to_string(dir.join("manifest.json")).with_context(|| format!("reading {}/manifest.json", dir.display()))?;
    Ok(serde_json::from_str(&s)?)
}
