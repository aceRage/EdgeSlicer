// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! A thin safe wrapper over Manifold 3.5.2's C API (bindings/c/include/manifold/manifoldc.h), declared by hand: the
//! manifold-csg-sys crate declares 3.5.5's API and builds 3.5.5 itself (see README.md, D6).
#![allow(non_camel_case_types)]
use crate::vec::Mesh;
use std::os::raw::{c_int, c_void};

#[repr(C)]
pub struct ManifoldManifold {
    _p: [u8; 0],
}
#[repr(C)]
pub struct ManifoldManifoldVec {
    _p: [u8; 0],
}
#[repr(C)]
pub struct ManifoldMeshGL64 {
    _p: [u8; 0],
}
#[repr(C)]
pub struct ManifoldBox {
    _p: [u8; 0],
}
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct ManifoldVec3 {
    pub x: f64,
    pub y: f64,
    pub z: f64,
}

const OP_ADD: c_int = 0;

extern "C" {
    fn psw_import_meshgl64(
        verts: *const f64,
        nv: usize,
        tris: *const u64,
        nt: usize,
        tolerance: f64,
        merge: c_int,
        face_id: c_int,
        out_id: *mut u32,
    ) -> *mut ManifoldManifold;

    fn manifold_alloc_manifold() -> *mut ManifoldManifold;
    fn manifold_alloc_manifold_vec() -> *mut ManifoldManifoldVec;
    fn manifold_alloc_meshgl64() -> *mut ManifoldMeshGL64;
    fn manifold_alloc_box() -> *mut ManifoldBox;
    fn manifold_delete_manifold(m: *mut ManifoldManifold);
    fn manifold_delete_manifold_vec(m: *mut ManifoldManifoldVec);
    fn manifold_delete_meshgl64(m: *mut ManifoldMeshGL64);
    fn manifold_delete_box(b: *mut ManifoldBox);

    fn manifold_copy(mem: *mut c_void, m: *mut ManifoldManifold) -> *mut ManifoldManifold;
    fn manifold_difference(mem: *mut c_void, a: *mut ManifoldManifold, b: *mut ManifoldManifold) -> *mut ManifoldManifold;
    fn manifold_intersection(mem: *mut c_void, a: *mut ManifoldManifold, b: *mut ManifoldManifold) -> *mut ManifoldManifold;
    fn manifold_simplify(mem: *mut c_void, m: *mut ManifoldManifold, tolerance: f64) -> *mut ManifoldManifold;
    fn manifold_decompose(mem: *mut c_void, m: *mut ManifoldManifold) -> *mut ManifoldManifoldVec;
    fn manifold_manifold_empty_vec(mem: *mut c_void) -> *mut ManifoldManifoldVec;
    fn manifold_manifold_vec_length(ms: *mut ManifoldManifoldVec) -> usize;
    fn manifold_manifold_vec_get(mem: *mut c_void, ms: *mut ManifoldManifoldVec, idx: usize) -> *mut ManifoldManifold;
    fn manifold_manifold_vec_push_back(ms: *mut ManifoldManifoldVec, m: *mut ManifoldManifold);
    fn manifold_batch_boolean(mem: *mut c_void, ms: *mut ManifoldManifoldVec, op: c_int) -> *mut ManifoldManifold;
    fn manifold_status(m: *mut ManifoldManifold) -> c_int;
    fn manifold_is_empty(m: *mut ManifoldManifold) -> c_int;
    fn manifold_num_tri(m: *mut ManifoldManifold) -> usize;
    fn manifold_volume(m: *mut ManifoldManifold) -> f64;
    fn manifold_original_id(m: *mut ManifoldManifold) -> c_int;
    fn manifold_bounding_box(mem: *mut c_void, m: *mut ManifoldManifold) -> *mut ManifoldBox;
    fn manifold_box_min(b: *mut ManifoldBox) -> ManifoldVec3;
    fn manifold_box_max(b: *mut ManifoldBox) -> ManifoldVec3;

    fn manifold_get_meshgl64(mem: *mut c_void, m: *mut ManifoldManifold) -> *mut ManifoldMeshGL64;
    fn manifold_meshgl64_num_prop(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_vert_properties_length(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_tri_length(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_run_index_length(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_run_original_id_length(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_face_id_length(m: *mut ManifoldMeshGL64) -> usize;
    fn manifold_meshgl64_vert_properties(mem: *mut c_void, m: *mut ManifoldMeshGL64) -> *mut f64;
    fn manifold_meshgl64_tri_verts(mem: *mut c_void, m: *mut ManifoldMeshGL64) -> *mut u64;
    fn manifold_meshgl64_run_index(mem: *mut c_void, m: *mut ManifoldMeshGL64) -> *mut u64;
    fn manifold_meshgl64_run_original_id(mem: *mut c_void, m: *mut ManifoldMeshGL64) -> *mut u32;
    fn manifold_meshgl64_face_id(mem: *mut c_void, m: *mut ManifoldMeshGL64) -> *mut u64;
}

/// An owned Manifold.
pub struct Mf(*mut ManifoldManifold);
unsafe impl Send for Mf {}
unsafe impl Sync for Mf {}

impl Drop for Mf {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { manifold_delete_manifold(self.0) }
        }
    }
}

impl Clone for Mf {
    fn clone(&self) -> Mf {
        unsafe { Mf(manifold_copy(manifold_alloc_manifold() as *mut c_void, self.0)) }
    }
}

/// An export: f32 vertices (as ColorSplitDetail::from_meshgl64), plus per triangle the run's original ID and faceID.
pub struct Export {
    pub mesh: Mesh,
    pub pos64: Vec<[f64; 3]>,
    pub orig: Vec<u32>,
    pub face_id: Vec<u64>,
}

fn vec_of(ms: *mut ManifoldManifoldVec) -> Vec<Mf> {
    unsafe {
        let n = manifold_manifold_vec_length(ms);
        let mut out = Vec::with_capacity(n);
        for i in 0..n {
            out.push(Mf(manifold_manifold_vec_get(manifold_alloc_manifold() as *mut c_void, ms, i)));
        }
        manifold_delete_manifold_vec(ms);
        out
    }
}

impl Mf {
    /// ColorSplitDetail::to_manifold64: tolerance 1e-5, Merge(), AsOriginal(). None when Manifold throws.
    pub fn import(m: &Mesh) -> Option<Mf> {
        Self::import_ext(m, false).map(|x| x.0)
    }
    /// The import with its original ID; `face_id` passes the triangle index as faceID (see shim/psw_manifold.cpp).
    pub fn import_ext(m: &Mesh, face_id: bool) -> Option<(Mf, u32)> {
        let verts: Vec<f64> = m.v.iter().flat_map(|p| [p[0] as f64, p[1] as f64, p[2] as f64]).collect();
        let tris: Vec<u64> = m.t.iter().flat_map(|t| [t[0] as u64, t[1] as u64, t[2] as u64]).collect();
        let mut id = 0u32;
        let p = unsafe { psw_import_meshgl64(verts.as_ptr(), m.v.len(), tris.as_ptr(), m.t.len(), 1e-5, 1, face_id as c_int, &mut id) };
        if p.is_null() {
            None
        } else {
            Some((Mf(p), id))
        }
    }
    pub fn status(&self) -> i32 {
        unsafe { manifold_status(self.0) }
    }
    pub fn ok(&self) -> bool {
        self.status() == 0
    }
    pub fn is_empty(&self) -> bool {
        unsafe { manifold_is_empty(self.0) != 0 }
    }
    pub fn num_tri(&self) -> usize {
        unsafe { manifold_num_tri(self.0) }
    }
    pub fn volume(&self) -> f64 {
        unsafe { manifold_volume(self.0) }
    }
    pub fn original_id(&self) -> i32 {
        unsafe { manifold_original_id(self.0) }
    }
    pub fn simplify(&self, tol: f64) -> Mf {
        unsafe { Mf(manifold_simplify(manifold_alloc_manifold() as *mut c_void, self.0, tol)) }
    }
    pub fn minus(&self, o: &Mf) -> Mf {
        unsafe { Mf(manifold_difference(manifold_alloc_manifold() as *mut c_void, self.0, o.0)) }
    }
    pub fn and(&self, o: &Mf) -> Mf {
        unsafe { Mf(manifold_intersection(manifold_alloc_manifold() as *mut c_void, self.0, o.0)) }
    }
    pub fn decompose(&self) -> Vec<Mf> {
        unsafe { vec_of(manifold_decompose(manifold_alloc_manifold_vec() as *mut c_void, self.0)) }
    }
    /// ps_union: BatchBoolean(Add), or the one part itself.
    pub fn union_all(parts: &[Mf]) -> Mf {
        if parts.len() == 1 {
            return parts[0].clone();
        }
        unsafe {
            let ms = manifold_manifold_empty_vec(manifold_alloc_manifold_vec() as *mut c_void);
            for p in parts {
                manifold_manifold_vec_push_back(ms, p.0);
            }
            let r = Mf(manifold_batch_boolean(manifold_alloc_manifold() as *mut c_void, ms, OP_ADD));
            manifold_delete_manifold_vec(ms);
            r
        }
    }
    pub fn bbox(&self) -> ([f64; 3], [f64; 3]) {
        unsafe {
            let b = manifold_bounding_box(manifold_alloc_box() as *mut c_void, self.0);
            let lo = manifold_box_min(b);
            let hi = manifold_box_max(b);
            manifold_delete_box(b);
            ([lo.x, lo.y, lo.z], [hi.x, hi.y, hi.z])
        }
    }
    pub fn export(&self) -> Export {
        unsafe {
            let gl = manifold_get_meshgl64(manifold_alloc_meshgl64() as *mut c_void, self.0);
            let np = manifold_meshgl64_num_prop(gl);
            let mut vp = vec![0f64; manifold_meshgl64_vert_properties_length(gl)];
            manifold_meshgl64_vert_properties(vp.as_mut_ptr() as *mut c_void, gl);
            let mut tv = vec![0u64; manifold_meshgl64_tri_length(gl)];
            manifold_meshgl64_tri_verts(tv.as_mut_ptr() as *mut c_void, gl);
            let mut ri = vec![0u64; manifold_meshgl64_run_index_length(gl)];
            if !ri.is_empty() {
                manifold_meshgl64_run_index(ri.as_mut_ptr() as *mut c_void, gl);
            }
            let mut ro = vec![0u32; manifold_meshgl64_run_original_id_length(gl)];
            if !ro.is_empty() {
                manifold_meshgl64_run_original_id(ro.as_mut_ptr() as *mut c_void, gl);
            }
            let mut fid = vec![0u64; manifold_meshgl64_face_id_length(gl)];
            if !fid.is_empty() {
                manifold_meshgl64_face_id(fid.as_mut_ptr() as *mut c_void, gl);
            }
            manifold_delete_meshgl64(gl);
            let nv = if np > 0 { vp.len() / np } else { 0 };
            let mut mesh = Mesh { v: Vec::with_capacity(nv), t: Vec::with_capacity(tv.len() / 3) };
            for i in 0..nv {
                mesh.v.push([vp[i * np] as f32, vp[i * np + 1] as f32, vp[i * np + 2] as f32]);
            }
            for i in (0..tv.len().saturating_sub(2)).step_by(3) {
                mesh.t.push([tv[i] as u32, tv[i + 1] as u32, tv[i + 2] as u32]);
            }
            let nt = mesh.t.len();
            let mut orig = vec![u32::MAX; nt];
            if ri.len() == ro.len() + 1 {
                for run in 0..ro.len() {
                    let (s, e) = ((ri[run] / 3) as usize, ((ri[run + 1] / 3) as usize).min(nt));
                    for f in s..e {
                        orig[f] = ro[run];
                    }
                }
            }
            if fid.len() != nt {
                fid = vec![u64::MAX; nt];
            }
            let pos64 = (0..nv).map(|i| [vp[i * np], vp[i * np + 1], vp[i * np + 2]]).collect();
            Export { mesh, pos64, orig, face_id: fid }
        }
    }
}
