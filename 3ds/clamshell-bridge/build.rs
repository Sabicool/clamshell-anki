// The clock wrapper corrects Horizon's local-time RTC to UTC for the backend.
fn main() {
    println!("cargo:rerun-if-changed=c/clock.c");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("horizon") {
        return;
    }
    let devkitpro = std::env::var("DEVKITPRO").unwrap_or_else(|_| "/opt/devkitpro".into());
    cc::Build::new()
        .compiler(format!("{devkitpro}/devkitARM/bin/arm-none-eabi-gcc"))
        .archiver(format!("{devkitpro}/devkitARM/bin/arm-none-eabi-ar"))
        .file("c/clock.c")
        .flag("-march=armv6k")
        .flag("-mtune=mpcore")
        .flag("-mfloat-abi=hard")
        .flag("-mtp=soft")
        .compile("clamshell_clock");
}
