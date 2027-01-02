//! What every tool that makes guest libraries shares. See main.rs for the one that lowers `.atto` and Wasm.
pub mod admit;
pub mod interface;
pub mod library;
pub mod machine;
pub mod sha256;
pub mod tools;

/// The input is not something this pipeline will lower.
#[derive(Debug)]
pub struct Refused(pub String);
impl From<std::io::Error> for Refused {
    fn from(error: std::io::Error) -> Self {
        Self(error.to_string())
    }
}
pub fn refuse<T>(why: impl Into<String>) -> Result<T, Refused> {
    Err(Refused(why.into()))
}
