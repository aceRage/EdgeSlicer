// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The one-pass split end to end on a synthetic sphere (a cap and an equator band): pieces, body, loose, the volume
//! rule, the output contract (design 1.3) and source-facet provenance, and determinism (O9).
use paint_split_worker::bvh::{closest_point_on_triangle, Bvh};
use paint_split_worker::field::{uv_sphere, Region};
use paint_split_worker::psm::Skin;
use paint_split_worker::split::assign_nearest_multi;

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

#[test]
fn sphere_cap_and_band_one_pass() {
    let sp = uv_sphere(10., 96, 48);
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
    let area = |c: i32| (0..sp.t.len()).filter(|&f| facet_comp[f] == c).map(|f| sp.area(f)).sum::<f64>();
    let areas = vec![area(0), area(1)];
    let region = Region { surface: sp.clone(), facet_comp, area: areas };
    let run = || assign_nearest_multi(&sp, &region, &[0, 1], &skin(), false, false);
    let a = run();
    assert!(a.error.is_none(), "{:?}", a.error);
    assert_eq!(a.pieces.len(), 2);
    // The rest stays one body: points near the axis are nearer to the poles than to the band.
    assert_eq!(a.loose.len(), 0);
    let total = a.body_volume + a.loose_volume + a.piece_volume.iter().sum::<f64>();
    assert!((total - a.source_volume).abs() <= 1e-5 * a.source_volume, "{total} vs {}", a.source_volume);
    let tree = Bvh::new(&sp.v, &sp.t);
    let mut outs = a.pieces.iter().collect::<Vec<_>>();
    outs.push(a.body.as_ref().unwrap());
    outs.extend(a.loose.iter());
    for o in outs {
        assert_eq!(o.mesh.closed_by_index(), (0, 0, 0), "output contract");
        // Every source-tagged facet lies on the source facet it names.
        for f in 0..o.mesh.t.len() {
            if o.attr[f] < 0 {
                continue;
            }
            let g = o.mesh.centroid(f);
            let [x, y, z] = sp.tri(o.attr[f] as usize);
            let d = (closest_point_on_triangle(g, x, y, z) - g).norm2();
            assert!(d <= 1e-8 || d <= tree.sq_dist(g) + 1e-10, "facet {f} names source {} at {d}", o.attr[f]);
        }
    }
    // faceID provenance (the --face-id import) names the same facets.
    let c = assign_nearest_multi(&sp, &region, &[0, 1], &skin(), false, true);
    assert!(c.error.is_none());
    for o in c.pieces.iter() {
        for f in 0..o.mesh.t.len() {
            if o.attr[f] >= 0 {
                let g = o.mesh.centroid(f);
                let [x, y, z] = sp.tri(o.attr[f] as usize);
                let d = (closest_point_on_triangle(g, x, y, z) - g).norm2();
                assert!(d <= 1e-8 || d <= tree.sq_dist(g) + 1e-10, "faceID: facet {f} names source {} at {d}", o.attr[f]);
            }
        }
    }
    let b = run();
    for (x, y) in a.pieces.iter().zip(b.pieces.iter()) {
        assert_eq!(x.mesh.v, y.mesh.v, "determinism");
        assert_eq!(x.mesh.t, y.mesh.t);
        assert_eq!(x.attr, y.attr);
    }
}

/// Timing on a 160k-facet sphere (cargo test --release -- --ignored --nocapture big_sphere).
#[test]
#[ignore]
fn big_sphere_timing() {
    let sp = uv_sphere(30., 400, 200);
    let facet_comp: Vec<i32> = (0..sp.t.len())
        .map(|f| {
            let z = sp.centroid(f).z;
            if z > 24. {
                0
            } else if z.abs() < 2.5 {
                1
            } else {
                -1
            }
        })
        .collect();
    let area = |c: i32| (0..sp.t.len()).filter(|&f| facet_comp[f] == c).map(|f| sp.area(f)).sum::<f64>();
    let areas = vec![area(0), area(1)];
    let region = Region { surface: sp.clone(), facet_comp, area: areas };
    let t = std::time::Instant::now();
    let a = assign_nearest_multi(&sp, &region, &[0, 1], &skin(), false, false);
    eprintln!("{} facets: {:.2} s total, {:?}", sp.t.len(), t.elapsed().as_secs_f64(), a.total);
    for (k, c) in a.claims.iter().enumerate() {
        eprintln!("claim {k}: {c:?}");
    }
}
