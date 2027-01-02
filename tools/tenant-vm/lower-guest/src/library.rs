//! Links a guest library, and checks that it has nothing in it that could reach past its tenant.
use crate::tools::Limits;
use crate::{machine, refuse, Refused};
use std::collections::{BTreeSet, HashSet};
use std::fs;
use std::path::{Path, PathBuf};

pub const MACOS: bool = cfg!(target_os = "macos");

/// Leaf functions lowered code may call. Each is reentrant and takes no lock, so a kill landing inside one leaves nothing
/// behind. Anything else in the library's imports refuses the build.
const ALLOWED_IMPORTS: &str = "
    memcpy memmove memset memcmp __memcpy_chk __memmove_chk __memset_chk bzero
    ceil ceilf floor floorf trunc truncf nearbyint nearbyintf rint rintf
    sqrt sqrtf fabs fabsf copysign copysignf fmin fminf fmax fmaxf
    __cxa_finalize __cxa_atexit dyld_stub_binder __gmon_start__ _ITM_deregisterTMCloneTable _ITM_registerTMCloneTable";
/// What the C library's start files and the linker put into each library on Linux.
pub const C_LIBRARY_CODE: [&str; 6] = [
    "deregister_tm_clones",
    "register_tm_clones",
    "__do_global_dtors_aux",
    "_do_global_dtors_aux",
    "frame_dummy",
    "__clang_call_terminate",
];

/// A new folder that only this user can enter, removed at the end.
pub struct Work(pub PathBuf);
impl Work {
    pub fn new() -> Result<Self, Refused> {
        use std::os::unix::fs::DirBuilderExt;
        for attempt in 0..100 {
            let now =
                std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |time| time.as_nanos());
            let path = std::env::temp_dir().join(format!("tenant-vm-lower-{}-{now:x}-{attempt}", std::process::id()));
            match fs::DirBuilder::new().mode(0o700).create(&path) {
                Ok(()) => return Ok(Self(path)),
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {}
                Err(error) => return refuse(format!("cannot make a work folder: {error}")),
            }
        }
        refuse("cannot make a work folder")
    }

    pub fn file(&self, name: &str) -> String {
        format!("{}/{name}", self.0.display())
    }
}
impl Drop for Work {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

pub fn library_name() -> &'static str {
    if MACOS {
        "guest.dylib"
    } else {
        "guest.so"
    }
}

/// Links `objects` with `clang`.
pub fn link(limits: &Limits, clang: &str, objects: &[String], library: &str) -> Result<(), Refused> {
    let flags = if MACOS {
        format!("-dynamiclib -Wl,-undefined,error -Wl,-install_name,{}", library_name())
    } else {
        "-shared -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,--no-undefined".into()
    };
    let mut arguments: Vec<&str> = flags.split_whitespace().collect();
    arguments.extend(["-o", library]);
    arguments.extend(objects.iter().map(String::as_str));
    limits.run("link", clang, &arguments)?;
    Ok(())
}

/// Names in sections that stay writable. Function-pointer tables in position-independent code are in relocated read-only
/// sections, which the symbol type alone cannot tell apart.
fn writable_symbols(listing: &str) -> Vec<&str> {
    let mut names = Vec::new();
    for line in listing.lines() {
        let words: Vec<&str> = line.split_whitespace().collect();
        let Some(&last) = words.last() else { continue };
        if MACOS {
            let Some((_, section)) = line.split_once("(__DATA") else { continue };
            let section = section.split(')').next().unwrap_or("").split_once(',').map_or("", |(_, section)| section);
            let name = last.strip_prefix('_').unwrap_or(last);
            let local = ["l_", "L", ".L", "ltmp"].iter().any(|start| name.starts_with(start));
            if ["__data", "__bss", "__common"].iter().any(|writable| section.starts_with(writable)) && !local {
                names.push(name);
            }
        } else if words.len() >= 4 {
            let section = words[words.len() - 3];
            let writable = [".data", ".bss", ".tdata", ".tbss", "COMMON"].contains(&section)
                || [".data.", ".bss.", ".tdata.", ".tbss."].iter().any(|start| section.starts_with(start));
            // A section also has a symbol of its own.
            if writable && !section.starts_with(".data.rel.ro") && last != section {
                names.push(last);
            }
        }
    }
    names
}

pub fn imports(listing: &str) -> Vec<&str> {
    let names = listing.lines().filter_map(|line| line.split_whitespace().last());
    names
        .map(|name| {
            let bare = name.split('@').next().unwrap_or(name);
            if MACOS {
                bare.strip_prefix('_').unwrap_or(bare)
            } else {
                bare
            }
        })
        .collect()
}

/// What a finished library may have in it.
pub struct Rules<'a> {
    pub limits: &'a Limits,
    pub nm: &'a str,
    pub objdump: &'a str,
    /// The one variable that may stay writable.
    pub writable: Option<&'a str>,
    /// Functions that are not the tenant's.
    pub trusted: HashSet<&'a str>,
    /// Whether each of the tenant's indirect calls must go through the clamp.
    pub clamped: bool,
}
impl Rules<'_> {
    pub fn check(&self, objects: &[String], library: &str) -> Result<(), Refused> {
        let listing = self.limits.text("nm", self.nm, &[if MACOS { "-g" } else { "-D" }, "-u", library])?;
        let bad: BTreeSet<&str> = imports(&listing)
            .into_iter()
            .filter(|name| !ALLOWED_IMPORTS.split_whitespace().any(|allowed| allowed == *name))
            .collect();
        if !bad.is_empty() {
            let names: Vec<&str> = bad.into_iter().collect();
            return refuse(format!("lowered code imports something it must not: {}", names.join(", ")));
        }
        for object in objects {
            let listing = if MACOS {
                self.limits.text("nm", self.nm, &["-m", object])?
            } else {
                self.limits.text("objdump", self.objdump, &["-t", object])?
            };
            if let Some(name) = writable_symbols(&listing).into_iter().find(|name| Some(*name) != self.writable) {
                return refuse(format!("writable global {name} in lowered code: it would be shared between tenants"));
            }
            let symbols = self.limits.text("nm", self.nm, &[object])?;
            if ["__tls_get_addr", "_tlv_bootstrap", " TLS", " tLS", ".tbss", ".tdata"]
                .iter()
                .any(|mark| symbols.contains(mark))
            {
                return refuse("thread-local storage in lowered code: it can allocate during a turn");
            }
        }
        let code = self.limits.text("disassembly", self.objdump, &["-d", "--no-show-raw-insn", library])?;
        let trusted = self.trusted.iter().copied().chain(C_LIBRARY_CODE).collect();
        machine::check(machine::CPU, &code, &trusted, self.clamped)
    }
}

pub fn quoted(text: &str) -> String {
    let mut out = String::from("\"");
    for c in text.chars() {
        match c {
            '"' | '\\' => out.extend(['\\', c]),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out + "\""
}
pub fn list<'a>(items: impl IntoIterator<Item = &'a String>) -> String {
    let items: Vec<String> = items.into_iter().map(|item| quoted(item)).collect();
    format!("[{}]", items.join(", "))
}

/// A process that has the old library mapped keeps it.
pub fn replace(path: &Path, contents: &[u8]) -> Result<(), Refused> {
    let new = path.with_extension(format!("new-{}", std::process::id()));
    fs::write(&new, contents)?;
    Ok(fs::rename(&new, path)?)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_writable_symbols() {
        let (listing, want) = if MACOS {
            ("0010 (__DATA,__data) non-external _g_bad\n0020 (__DATA,__bss) external _g_host\n0030 (__TEXT,__text) external _f\n0040 (__DATA_CONST,__const) non-external _table\n", vec!["g_bad", "g_host"])
        } else {
            ("0000 l    d  .data\t0000 .data\n0000 l     O .data\t0008 g_bad\n0000 l     O .bss.g_host\t0008 g_host\n0000 l     O .data.rel.ro.t\t0008 t\n0000 g     F .text\t0010 f\n", vec!["g_bad", "g_host"])
        };
        assert_eq!(writable_symbols(listing), want);
    }
    #[test]
    fn text_is_quoted_for_json() {
        assert_eq!(quoted("a\"b\\c\n"), r#""a\"b\\c\u000a""#);
    }
}
