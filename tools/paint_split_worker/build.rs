// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//
// Links Manifold 3.5.2 (the version deps/Manifold pins) built from the deps' own source with the C bindings on, and
// compiles shim/psw_manifold.cpp (the one call the 3.5.2 C API cannot make: an import with MeshGL64::tolerance set).
// Two layouts:
// - PSW_MANIFOLD_PREFIX: an installed Manifold (lib/manifold.lib, lib/manifoldc.lib, include/manifold/*.h), what the
//   CMake build makes (cmake/EdgePaintSplitWorker.cmake);
// - else PSW_MANIFOLD_DIR (a build tree: lib/Release/*.lib, include/) plus PSW_MANIFOLD_SRC (the source tree), as in
//   README.md "Building Manifold" (the P0 iteration layout under target/mf).
use std::env;
use std::path::PathBuf;

fn main() {
    let crate_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    println!("cargo:rerun-if-env-changed=PSW_MANIFOLD_PREFIX");
    println!("cargo:rerun-if-env-changed=PSW_MANIFOLD_DIR");
    println!("cargo:rerun-if-env-changed=PSW_MANIFOLD_SRC");
    println!("cargo:rerun-if-changed=shim/psw_manifold.cpp");
    let (lib, includes): (PathBuf, Vec<PathBuf>) = if let Ok(prefix) = env::var("PSW_MANIFOLD_PREFIX") {
        let p = PathBuf::from(prefix);
        (p.join("lib"), vec![p.join("include")])
    } else {
        let build = env::var("PSW_MANIFOLD_DIR").map(PathBuf::from).unwrap_or_else(|_| crate_dir.join("target/mf/build-par0"));
        let src = env::var("PSW_MANIFOLD_SRC").map(PathBuf::from).unwrap_or_else(|_| crate_dir.join("target/mf/src-3.5.2"));
        (build.join("lib/Release"), vec![src.join("include"), build.join("include"), src.join("bindings/c/include")])
    };
    assert!(lib.join("manifold.lib").exists(), "Manifold not built at {} (see README.md)", lib.display());
    let mut cc = cc::Build::new();
    for i in &includes {
        cc.include(i);
    }
    cc.cpp(true)
        .file("shim/psw_manifold.cpp")
        .define("NOMINMAX", None)
        .flag_if_supported("/std:c++17")
        .flag_if_supported("/EHsc")
        .compile("psw_manifold");
    println!("cargo:rustc-link-search=native={}", lib.display());
    println!("cargo:rustc-link-lib=static=manifoldc");
    println!("cargo:rustc-link-lib=static=manifold");
    // A MANIFOLD_PAR=ON build links TBB too (PSW_TBB_LIB_DIR: the directory with tbb12.lib).
    println!("cargo:rerun-if-env-changed=PSW_TBB_LIB_DIR");
    if let Ok(tbb) = env::var("PSW_TBB_LIB_DIR") {
        println!("cargo:rustc-link-search=native={tbb}");
        println!("cargo:rustc-link-lib=static=tbb12");
    }
}
