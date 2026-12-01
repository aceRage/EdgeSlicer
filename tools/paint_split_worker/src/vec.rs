// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! Small vector types: f64 for geometry, f32 for mesh storage (as indexed_triangle_set keeps it).
use std::ops::{Add, AddAssign, Div, Mul, Neg, Sub};

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct V3 {
    pub x: f64,
    pub y: f64,
    pub z: f64,
}

#[inline]
pub const fn v3(x: f64, y: f64, z: f64) -> V3 {
    V3 { x, y, z }
}

impl V3 {
    pub const ZERO: V3 = v3(0., 0., 0.);
    #[inline]
    pub fn dot(self, o: V3) -> f64 {
        self.x * o.x + self.y * o.y + self.z * o.z
    }
    #[inline]
    pub fn cross(self, o: V3) -> V3 {
        v3(self.y * o.z - self.z * o.y, self.z * o.x - self.x * o.z, self.x * o.y - self.y * o.x)
    }
    #[inline]
    pub fn norm2(self) -> f64 {
        self.dot(self)
    }
    #[inline]
    pub fn norm(self) -> f64 {
        self.norm2().sqrt()
    }
    #[inline]
    pub fn normalized(self) -> V3 {
        let n = self.norm();
        self / n
    }
    #[inline]
    pub fn min(self, o: V3) -> V3 {
        v3(self.x.min(o.x), self.y.min(o.y), self.z.min(o.z))
    }
    #[inline]
    pub fn max(self, o: V3) -> V3 {
        v3(self.x.max(o.x), self.y.max(o.y), self.z.max(o.z))
    }
    #[inline]
    pub fn abs(self) -> V3 {
        v3(self.x.abs(), self.y.abs(), self.z.abs())
    }
    #[inline]
    pub fn max_coeff(self) -> f64 {
        self.x.max(self.y).max(self.z)
    }
    #[inline]
    pub fn get(self, a: usize) -> f64 {
        match a {
            0 => self.x,
            1 => self.y,
            _ => self.z,
        }
    }
    #[inline]
    pub fn splat(s: f64) -> V3 {
        v3(s, s, s)
    }
    #[inline]
    pub fn to_f(self) -> F3 {
        [self.x as f32, self.y as f32, self.z as f32]
    }
    #[inline]
    pub fn all_finite(self) -> bool {
        self.x.is_finite() && self.y.is_finite() && self.z.is_finite()
    }
}

impl Add for V3 {
    type Output = V3;
    #[inline]
    fn add(self, o: V3) -> V3 {
        v3(self.x + o.x, self.y + o.y, self.z + o.z)
    }
}
impl AddAssign for V3 {
    #[inline]
    fn add_assign(&mut self, o: V3) {
        self.x += o.x;
        self.y += o.y;
        self.z += o.z;
    }
}
impl Sub for V3 {
    type Output = V3;
    #[inline]
    fn sub(self, o: V3) -> V3 {
        v3(self.x - o.x, self.y - o.y, self.z - o.z)
    }
}
impl Neg for V3 {
    type Output = V3;
    #[inline]
    fn neg(self) -> V3 {
        v3(-self.x, -self.y, -self.z)
    }
}
impl Mul<f64> for V3 {
    type Output = V3;
    #[inline]
    fn mul(self, s: f64) -> V3 {
        v3(self.x * s, self.y * s, self.z * s)
    }
}
impl Mul<V3> for f64 {
    type Output = V3;
    #[inline]
    fn mul(self, v: V3) -> V3 {
        v * self
    }
}
impl Div<f64> for V3 {
    type Output = V3;
    #[inline]
    fn div(self, s: f64) -> V3 {
        v3(self.x / s, self.y / s, self.z / s)
    }
}

pub type F3 = [f32; 3];

#[inline]
pub fn fd(p: F3) -> V3 {
    v3(p[0] as f64, p[1] as f64, p[2] as f64)
}

/// indexed_triangle_set: f32 vertices, i32-range indices.
#[derive(Clone, Debug, Default)]
pub struct Mesh {
    pub v: Vec<F3>,
    pub t: Vec<[u32; 3]>,
}

impl Mesh {
    pub fn tri(&self, f: usize) -> [V3; 3] {
        let t = self.t[f];
        [fd(self.v[t[0] as usize]), fd(self.v[t[1] as usize]), fd(self.v[t[2] as usize])]
    }
    pub fn area(&self, f: usize) -> f64 {
        let [a, b, c] = self.tri(f);
        0.5 * (b - a).cross(c - a).norm()
    }
    pub fn centroid(&self, f: usize) -> V3 {
        let [a, b, c] = self.tri(f);
        (a + b + c) / 3.
    }
    /// its_volume: the signed volume (f32 cross products accumulated in double, as admesh does it closely enough).
    pub fn volume(&self) -> f64 {
        let mut vol = 0.;
        for f in 0..self.t.len() {
            let [a, b, c] = self.tri(f);
            vol += a.dot(b.cross(c));
        }
        vol / 6.
    }
    pub fn flip(&mut self) {
        for t in &mut self.t {
            t.swap(1, 2);
        }
    }
    /// The float face normal (its_face_normal: computed in f32, then normalised).
    pub fn face_normal_f(&self, f: usize) -> V3 {
        let t = self.t[f];
        let a = self.v[t[0] as usize];
        let b = self.v[t[1] as usize];
        let c = self.v[t[2] as usize];
        let e1 = [b[0] - a[0], b[1] - a[1], b[2] - a[2]];
        let e2 = [c[0] - a[0], c[1] - a[1], c[2] - a[2]];
        let n = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]];
        let l = (n[0] * n[0] + n[1] * n[1] + n[2] * n[2]).sqrt();
        v3((n[0] / l) as f64, (n[1] / l) as f64, (n[2] / l) as f64)
    }
    pub fn bbox(&self) -> (V3, V3) {
        let mut lo = V3::splat(f64::MAX);
        let mut hi = V3::splat(-f64::MAX);
        for p in &self.v {
            lo = lo.min(fd(*p));
            hi = hi.max(fd(*p));
        }
        (lo, hi)
    }
    /// Edge use by index: (open half-edge count, edges used by more than two faces, degenerate faces).
    pub fn closed_by_index(&self) -> (usize, usize, usize) {
        let mut e: Vec<u64> = Vec::with_capacity(self.t.len() * 3);
        let mut degen = 0;
        for t in &self.t {
            if t[0] == t[1] || t[1] == t[2] || t[2] == t[0] {
                degen += 1;
            }
            for k in 0..3 {
                let (a, b) = (t[k], t[(k + 1) % 3]);
                e.push(((a as u64) << 32) | b as u64);
            }
        }
        e.sort_unstable();
        let mut open = 0;
        let mut many = 0;
        let mut i = 0;
        while i < e.len() {
            let mut j = i;
            while j < e.len() && e[j] == e[i] {
                j += 1;
            }
            if j - i > 1 {
                many += 1;
            }
            let rev = (e[i] << 32) | (e[i] >> 32);
            if e.binary_search(&rev).is_err() {
                open += 1;
            }
            i = j;
        }
        (open, many, degen)
    }
}
