use std::path::PathBuf;

fn main() {
    let cuda =
        PathBuf::from(std::env::var("CUDA_PATH").unwrap_or_else(|_| "/usr/local/cuda".into()));
    println!("cargo:rerun-if-env-changed=CUDA_PATH");
    for f in ["gpu.c", "gpu.h", "enc.c", "internal.h"] {
        println!("cargo:rerun-if-changed=csrc/{f}");
    }

    // nvEncodeAPI.h comes from libffmpeg-nvenc-dev (/usr/include/ffnvcodec).
    cc::Build::new()
        .file("csrc/gpu.c")
        .file("csrc/enc.c")
        .include(cuda.join("include"))
        .std("c11")
        .flag("-Wall")
        .flag("-Wextra")
        .warnings_into_errors(true)
        .compile("gpu");

    // libcuda.so comes with the driver (/usr/lib/x86_64-linux-gnu).
    println!("cargo:rustc-link-lib=dylib=cuda");
    println!("cargo:rustc-link-lib=dylib=EGL");
    // libnvidia-encode.so.1 is opened at runtime with dlopen.
    println!("cargo:rustc-link-lib=dylib=dl");
}
