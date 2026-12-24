// native/render_abi.h as Rust (bindgen, build.rs)
#![allow(non_camel_case_types, non_snake_case, non_upper_case_globals, dead_code)]
include!(concat!(env!("OUT_DIR"), "/render_abi.rs"));
