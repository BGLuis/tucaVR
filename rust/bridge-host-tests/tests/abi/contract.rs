//! C++ declares the bridge by hand, so nothing but these checks notices a signature that differs.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

/// Return type first, then the arguments.
type Signatures = BTreeMap<String, Vec<String>>;

fn repo() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../..")
}

fn without_comments(source: &str) -> String {
    source
        .lines()
        .map(|line| line.split("//").next().unwrap())
        .collect::<Vec<_>>()
        .join("\n")
}

fn rust_signature(declaration: &str) -> (String, Vec<String>) {
    let (name, rest) = declaration.split_once('(').unwrap();
    let (args, ret) = rest.rsplit_once(')').unwrap();
    let ret = ret.trim().strip_prefix("->").unwrap_or("()").trim();
    let types = args
        .split(',')
        .filter_map(|arg| arg.split_once(':'))
        .map(|(_, ty)| ty);
    let short = |ty: &str| {
        let (prefix, path) = ty.trim().rsplit_once(' ').unwrap_or(("", ty.trim()));
        format!("{prefix} {}", path.rsplit("::").next().unwrap())
            .trim()
            .to_string()
    };
    (
        name.trim().to_string(),
        std::iter::once(ret).chain(types).map(short).collect(),
    )
}

fn bridge_exports() -> Signatures {
    let mut exports = Signatures::new();
    for entry in std::fs::read_dir(repo().join("rust/bridge/src")).unwrap() {
        let source = without_comments(&std::fs::read_to_string(entry.unwrap().path()).unwrap());
        for item in source.split("#[no_mangle]").skip(1) {
            let (_, function) = item.split_once("extern \"C\" fn ").unwrap();
            let (name, types) = rust_signature(function.split_once('{').unwrap().0);
            assert!(
                exports.insert(name.clone(), types).is_none(),
                "{name} is exported twice"
            );
        }
    }
    exports
}

#[test]
fn the_tests_call_the_abi_the_bridge_exports() {
    let (_, declarations) = include_str!("ffi.rs").split_once("extern \"C\" {").unwrap();
    let declared: Signatures = declarations
        .split("pub fn ")
        .skip(1)
        .map(|item| rust_signature(item.split_once(';').unwrap().0))
        .collect();
    assert_eq!(declared, bridge_exports());
}

/// How the AArch64 C ABI passes a type; `int` for a `u32` is a mismatch on paper only.
fn rust_class(ty: &str) -> &str {
    match ty {
        _ if ty.starts_with('*') => "pointer",
        "()" => "void",
        "u32" | "i32" => "32-bit",
        "u64" | "i64" | "usize" => "64-bit",
        "f32" | "bool" => ty,
        _ => panic!("unknown type {ty}"),
    }
}

fn cpp_class(ty: &str) -> &'static str {
    match ty {
        _ if ty.contains('*') => "pointer",
        "void" => "void",
        "uint32_t" | "int32_t" | "int" => "32-bit",
        "uint64_t" | "int64_t" | "size_t" => "64-bit",
        "float" => "f32",
        "bool" => "bool",
        _ => panic!("unknown C++ type {ty}"),
    }
}

/// Prototypes inside `extern "C" { … }` blocks.
fn cpp_declarations(source: &str) -> Vec<(String, Vec<String>)> {
    let mut found = Vec::new();
    for block in source.split("extern \"C\" {").skip(1) {
        let block = block.split_once("\n}").unwrap().0;
        for statement in block.split(';').map(str::trim).filter(|s| s.ends_with(')')) {
            let statement = statement
                .replace("__attribute__((weak))", "")
                .replace("extern ", "");
            let (head, args) = statement.trim().split_once('(').unwrap();
            let split = head
                .rfind(|ch: char| ch.is_whitespace() || ch == '*')
                .unwrap();
            let (ret, name) = head.split_at(split + 1);
            let args = args.trim_end_matches(')').split(',').map(str::trim);
            let types = args.filter(|arg| !arg.is_empty()).map(|arg| {
                let split = arg
                    .rfind(|ch: char| ch.is_whitespace() || ch == '*')
                    .unwrap();
                arg[..=split].trim().to_string()
            });
            let signature = std::iter::once(ret.trim().to_string()).chain(types);
            found.push((name.to_string(), signature.collect()));
        }
    }
    found
}

#[test]
fn cpp_declares_the_bridge_as_it_is() {
    let exports = bridge_exports();
    let sources = ["vr_player_jni_vulkan.cpp", "vr_player_app_vulkan.cpp"].map(|file| {
        without_comments(&std::fs::read_to_string(repo().join("native/src").join(file)).unwrap())
    });
    let mut checked = 0;
    for (name, cpp) in sources.iter().flat_map(|source| cpp_declarations(source)) {
        let Some(rust) = exports.get(&name) else {
            let defined_in_cpp = format!(" {name}(");
            assert!(
                sources.iter().any(|source| source
                    .split("extern \"C\" ")
                    .any(|s| !s.starts_with('{')
                        && s.split('{').next().unwrap().contains(&defined_in_cpp))),
                "C++ declares {name}, which nobody defines"
            );
            continue;
        };
        let rust: Vec<&str> = rust.iter().map(|ty| rust_class(ty)).collect();
        let cpp: Vec<&str> = cpp.iter().map(|ty| cpp_class(ty)).collect();
        assert_eq!(cpp, rust, "{name}");
        checked += 1;
    }
    assert!(checked > 200, "only {checked} declarations found");
}
