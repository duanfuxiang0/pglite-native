use std::{env, path::PathBuf};

fn main() {
    println!("cargo:rerun-if-env-changed=PGLITE_NATIVE_DIST");
    let dist = env::var_os("PGLITE_NATIVE_DIST")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("../../dist"));
    let lib = dist
        .join("lib")
        .canonicalize()
        .expect("build libpglite first");
    println!("cargo:rustc-link-search=native={}", lib.display());
    println!("cargo:rustc-link-lib=dylib=pglite");
    println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib.display());
}
