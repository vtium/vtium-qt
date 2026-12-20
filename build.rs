fn main() {
    let qt = pkg_config::Config::new()
        .atleast_version("6.7")
        .cargo_metadata(false)
        .probe("Qt6Widgets")
        .expect("Qt 6.7 Widgets development files");
    cxx_build::bridge("src/main.rs")
        .file("src/window.cpp")
        .includes(qt.include_paths)
        .std("c++17")
        .flag("-fPIC")
        .define("QT_NO_KEYWORDS", None)
        .compile("vtium-qt-window");
    pkg_config::probe_library("Qt6Widgets").unwrap();
    println!("cargo:rustc-link-lib=util");
    for path in ["src/main.rs", "src/window.cpp", "src/window.h"] {
        println!("cargo:rerun-if-changed={path}");
    }
}
