// Runs on vOS as part of the build: tells the program which target it was built for.
fn main() {
    let target = std::env::var("TARGET").unwrap();
    println!("cargo:rustc-env=DEMO_TARGET={target}");
}
