// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//
// Links Manifold 3.5.2 (the version deps/Manifold pins) built from the deps' own source with the C bindings on, and
// compiles shim/psw_manifold.cpp (the one call the 3.5.2 C API cannot make: an import with MeshGL64::tolerance set).
// See README.md "Building Manifold" for the cmake line. PSW_MANIFOLD_DIR is that build's root (it holds
// lib/Release/*.lib and include/), PSW_MANIFOLD_SRC the source tree.
use std::env;
use std::path::PathBuf;

fn main() {
    let crate_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let build = env::var("PSW_MANIFOLD_DIR").map(PathBuf::from).unwrap_or_else(|_| crate_dir.join("target/mf/build-par0"));
    let src = env::var("PSW_MANIFOLD_SRC").map(PathBuf::from).unwrap_or_else(|_| crate_dir.join("target/mf/src-3.5.2"));
    println!("cargo:rerun-if-env-changed=PSW_MANIFOLD_DIR");
    println!("cargo:rerun-if-env-changed=PSW_MANIFOLD_SRC");
    println!("cargo:rerun-if-changed=shim/psw_manifold.cpp");
    let lib = build.join("lib/Release");
    assert!(lib.join("manifold.lib").exists(), "Manifold not built at {} (see README.md)", lib.display());
    cc::Build::new()
        .cpp(true)
        .file("shim/psw_manifold.cpp")
        .include(src.join("include"))
        .include(build.join("include"))
        .include(src.join("bindings/c/include"))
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
