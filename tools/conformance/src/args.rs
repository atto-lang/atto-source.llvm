//! Command-line options: `--name value`, `--name=value` and plain flags.

use crate::Result;
use std::collections::BTreeMap;

pub struct Args {
    values: BTreeMap<String, String>,
    pub rest: Vec<String>,
}

impl Args {
    pub fn parse(raw: &[String], valued: &[&str], flags: &[&str]) -> Result<Self> {
        let mut values = BTreeMap::new();
        let mut rest = Vec::new();
        let mut items = raw.iter();
        while let Some(item) = items.next() {
            let Some(body) = item.strip_prefix("--") else {
                rest.push(item.clone());
                continue;
            };
            let (name, inline) = match body.split_once('=') {
                Some((name, value)) => (name, Some(value.to_string())),
                None => (body, None),
            };
            let value = if flags.contains(&name) && inline.is_none() {
                String::new()
            } else if valued.contains(&name) {
                match inline.or_else(|| items.next().cloned()) {
                    Some(value) => value,
                    None => return Err(format!("--{name} needs a value")),
                }
            } else {
                return Err(format!("unknown option --{body}"));
            };
            if values.insert(name.to_string(), value).is_some() {
                return Err(format!("--{name} is given twice"));
            }
        }
        Ok(Self { values, rest })
    }

    pub fn has(&self, name: &str) -> bool {
        self.values.contains_key(name)
    }

    pub fn get(&self, name: &str) -> Option<&str> {
        self.values.get(name).map(String::as_str)
    }

    pub fn required(&self, name: &str) -> Result<&str> {
        self.get(name).ok_or_else(|| format!("--{name} is required"))
    }

    pub fn number(&self, name: &str, default: u64, low: u64, high: u64) -> Result<u64> {
        let value = match self.get(name) {
            Some(text) => text.parse().map_err(|_| format!("--{name} must be a number"))?,
            None => default,
        };
        if (low..=high).contains(&value) {
            Ok(value)
        } else {
            Err(format!("--{name} must be {low}..{high}"))
        }
    }
}

/// Splits a command like a POSIX shell, without expansions. No shell runs it.
pub fn split(command: &str) -> Result<Vec<String>> {
    let mut words = Vec::new();
    let mut word: Option<String> = None;
    let mut chars = command.chars();
    while let Some(c) = chars.next() {
        match c {
            '\'' | '"' => {
                let text = word.get_or_insert_with(String::new);
                loop {
                    match chars.next() {
                        None => return Err("unclosed quote in command".into()),
                        Some(end) if end == c => break,
                        Some('\\') if c == '"' => match chars.next() {
                            Some(next @ ('"' | '\\' | '$' | '`')) => text.push(next),
                            Some(next) => text.extend(['\\', next]),
                            None => return Err("unclosed quote in command".into()),
                        },
                        Some(other) => text.push(other),
                    }
                }
            }
            '\\' => match chars.next() {
                Some(next) => word.get_or_insert_with(String::new).push(next),
                None => return Err("command ends with a backslash".into()),
            },
            c if c.is_whitespace() => words.extend(word.take()),
            c => word.get_or_insert_with(String::new).push(c),
        }
    }
    words.extend(word);
    Ok(words)
}

/// An argv with exactly one `{source}` in it.
pub fn template(command: &str) -> Result<Vec<String>> {
    let argv = split(command)?;
    let places: usize = argv.iter().map(|word| word.matches("{source}").count()).sum();
    if places != 1 {
        return Err("the command must contain {source} exactly once".into());
    }
    Ok(argv)
}

pub fn fill(argv: &[String], source: &str) -> Vec<String> {
    argv.iter().map(|word| word.replace("{source}", source)).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_command_has_one_placeholder() {
        for command in ["", "clang foo", "tool {source} {source}", "tool {source}{source}", "tool '{source}"] {
            assert!(template(command).is_err(), "{command}");
        }
        assert_eq!(template("compiler {source}").unwrap(), ["compiler", "{source}"]);
    }

    #[test]
    fn words_are_split_like_a_shell() {
        let words = split(r#"a 'b c' "d \"e\" \n" f\ g '' h'i'"#).unwrap();
        assert_eq!(words, ["a", "b c", r#"d "e" \n"#, "f g", "", "hi"]);
    }

    #[test]
    fn options_are_checked() {
        let raw = |text: &str| split(text).unwrap();
        let args = Args::parse(&raw("--count 3 --go --name=x=y file"), &["count", "name"], &["go"]).unwrap();
        assert_eq!(args.number("count", 1, 1, 5), Ok(3));
        assert_eq!(args.get("name"), Some("x=y"));
        assert!(args.has("go") && args.rest == ["file"]);
        assert!(args.number("count", 1, 4, 5).is_err());
        for bad in ["--other 1", "--count", "--count 1 --count 2", "--go=1"] {
            assert!(Args::parse(&raw(bad), &["count"], &["go"]).is_err(), "{bad}");
        }
    }
}
