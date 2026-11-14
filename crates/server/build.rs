//! Builds the web client (`npm run build` in web/) into OUT_DIR and generates
//! `web_assets.rs`, which embeds every built file, so the server binary carries its page.
//! Reruns only when something under web/ that goes into the build changes.

use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::{env, fs};

fn main() {
    let web = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../web");
    let web = web.canonicalize().unwrap_or_else(|_| panic!("{} not found", web.display()));
    for input in ["src", "public", "index.html", "package.json", "package-lock.json", "vite.config.ts", "tsconfig.json"] {
        println!("cargo:rerun-if-changed={}", web.join(input).display());
    }

    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let dist = out.join("web");
    if !web.join("node_modules").exists() {
        npm(&web, &["ci"]);
    }
    let dist_arg = dist.to_str().expect("OUT_DIR is not UTF-8");
    npm(&web, &["run", "build", "--", "--outDir", dist_arg, "--emptyOutDir"]);

    let mut files = Vec::new();
    collect(&dist, &mut files);
    files.sort();
    let mut code = String::from("/// Built web client: (URL path, contents).\npub static ASSETS: &[(&str, &[u8])] = &[\n");
    for file in &files {
        let rel = file.strip_prefix(&dist).unwrap().to_str().expect("non-UTF-8 file name in web build");
        writeln!(code, "    ({:?}, include_bytes!({:?})),", format!("/{rel}"), file.to_str().unwrap()).unwrap();
    }
    code.push_str("];\n");
    fs::write(out.join("web_assets.rs"), code).unwrap();
}

fn npm(dir: &Path, args: &[&str]) {
    let status = Command::new("npm").args(args).current_dir(dir).status().unwrap_or_else(|e| {
        panic!("running `npm {}`: {e}\nThe server embeds the web client, which needs Node.js and npm to build.", args.join(" "))
    });
    if !status.success() {
        panic!("`npm {}` in {} failed ({status})", args.join(" "), dir.display());
    }
}

fn collect(dir: &Path, files: &mut Vec<PathBuf>) {
    for entry in fs::read_dir(dir).unwrap() {
        let path = entry.unwrap().path();
        if path.is_dir() {
            collect(&path, files);
        } else {
            files.push(path);
        }
    }
}
