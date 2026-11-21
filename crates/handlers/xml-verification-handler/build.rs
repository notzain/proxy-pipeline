fn main() {
    println!("cargo:rerun-if-env-changed=LIBXML2_LIB_DIR");
    println!("cargo:rerun-if-env-changed=LIBICONV_LIB_DIR");
    if let Ok(lib_dir) = std::env::var("LIBXML2_LIB_DIR") {
        println!("cargo:rustc-link-search=native={lib_dir}");
        if let Ok(iconv_dir) = std::env::var("LIBICONV_LIB_DIR") {
            println!("cargo:rustc-link-search=native={iconv_dir}");
            println!("cargo:rustc-link-lib=static=iconv");
        } else {
            println!("cargo:rustc-link-lib=iconv");
        }
        println!("cargo:rustc-link-lib=static=xml2");
        println!("cargo:rustc-link-lib=z");
    } else {
        println!("cargo:rustc-link-lib=xml2");
    }
}
