//! Names, sizes and ranges as they come from a browser.

const MAX_NAME: usize = 200;

/// Percent-decoding; None when the result is not UTF-8.
pub fn decode(s: &str) -> Option<String> {
    let (b, mut out, mut i) = (s.as_bytes(), Vec::with_capacity(s.len()), 0);
    let hex = |c: u8| (c as char).to_digit(16).map(|d| d as u8);
    while i < b.len() {
        if b[i] == b'%' {
            out.push(hex(*b.get(i + 1)?)? * 16 + hex(*b.get(i + 2)?)?);
            i += 3;
        } else {
            out.push(b[i]);
            i += 1;
        }
    }
    String::from_utf8(out).ok()
}

pub fn encode(s: &str) -> String {
    s.bytes()
        .map(|b| {
            if b.is_ascii_alphanumeric() || b"-._~".contains(&b) {
                char::from(b).to_string()
            } else {
                format!("%{b:02X}")
            }
        })
        .collect()
}

pub fn escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        match c {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            '\'' => out.push_str("&#39;"),
            c => out.push(c),
        }
    }
    out
}

/// A text as HTML, with its web addresses as links. Only http and https: nothing that could run in the page.
pub fn with_links(s: &str) -> String {
    let (mut out, mut rest) = (String::with_capacity(s.len() * 2), s);
    while let Some(at) = ["http://", "https://"].iter().filter_map(|p| rest.find(p)).min() {
        out += &escape(&rest[..at]);
        rest = &rest[at..];
        let end = rest.find(|c: char| c.is_whitespace() || invisible(c) || "<>\"".contains(c)).unwrap_or(rest.len());
        let url = rest[..end].trim_end_matches(['.', ',', ';', ':', '!', '?', ')', ']', '\'']);
        let shown = escape(url);
        if url.ends_with('/') && url.matches('/').count() == 2 {
            out += &shown; // "http://" alone
        } else {
            out += &format!("<a href=\"{shown}\" target=_blank rel=\"noopener noreferrer\">{shown}</a>");
        }
        rest = &rest[url.len()..];
    }
    out + &escape(rest)
}

pub fn query_value(query: &str, key: &str) -> Option<String> {
    let value = query.split('&').find_map(|p| p.split_once('=').filter(|(k, _)| *k == key))?.1;
    decode(&value.replace('+', " "))
}

/// Characters that are not seen, or that turn the rest of a name around ("photo<U+202E>gpj.exe").
fn invisible(c: char) -> bool {
    c.is_control() || matches!(c as u32, 0x200b..=0x200f | 0x2028..=0x202e | 0x2060..=0x206f | 0xfeff)
}

/// One plain, visible file name out of whatever was sent: no path, no control characters, no leading dot.
pub fn safe_name(s: &str) -> String {
    let last = s.rsplit(['/', '\\']).next().unwrap_or_default();
    let clean: String = last.chars().filter(|c| !invisible(*c)).map(|c| if c == ':' { '-' } else { c }).collect();
    let clean = clean.trim().trim_start_matches(['.', ' ']);
    let (stem, ext) = match split(clean) {
        (stem, ext) if ext.len() <= 20 => (stem, ext),
        _ => (clean, ""),
    };
    let mut end = stem.len().min(MAX_NAME - ext.len());
    while !stem.is_char_boundary(end) {
        end -= 1;
    }
    let name = format!("{}{ext}", &stem[..end]);
    if name.is_empty() {
        "File".into()
    } else {
        name
    }
}

/// "a.jpg" -> ("a", ".jpg")
fn split(name: &str) -> (&str, &str) {
    match name.rfind('.') {
        Some(i) if i > 0 => name.split_at(i),
        _ => (name, ""),
    }
}

/// "a.jpg", then "a 2.jpg", "a 3.jpg", ...
pub fn free_name(name: &str, i: u32) -> String {
    let (stem, ext) = split(name);
    if i == 1 {
        name.into()
    } else {
        format!("{stem} {i}{ext}")
    }
}

pub fn size_text(n: u64) -> String {
    match n {
        1 => "1 byte".into(),
        0..=999 => format!("{n} bytes"),
        1_000..=999_999 => format!("{} KB", n / 1000),
        1_000_000..=999_999_999 => format!("{:.1} MB", n as f64 / 1e6),
        _ => format!("{:.2} GB", n as f64 / 1e9),
    }
}

/// A Range header for a file of `len` bytes: Ok(Some((from, to))) with `to` excluded, Ok(None) to ignore it (another
/// unit, several ranges), Err when it lies outside the file.
pub fn parse_range(h: &str, len: u64) -> Result<Option<(u64, u64)>, ()> {
    let Some((a, b)) = h.trim().strip_prefix("bytes=").and_then(|r| r.split_once('-')) else {
        return Ok(None);
    };
    let (a, b) = (a.trim(), b.trim());
    let (from, to) = match (a.parse::<u64>(), b.parse::<u64>()) {
        (Ok(a), Ok(b)) if a <= b => (a, b.saturating_add(1).min(len)),
        (Ok(a), Err(_)) if b.is_empty() => (a, len),
        (Err(_), Ok(n)) if a.is_empty() && n > 0 => (len.saturating_sub(n), len),
        _ => return Ok(None),
    };
    if from >= len {
        Err(())
    } else {
        Ok(Some((from, to)))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_stay_in_the_folder() {
        for (given, want) in [
            ("a.jpg", "a.jpg"),
            ("../../etc/passwd", "passwd"),
            ("..\\x\\evil.txt", "evil.txt"),
            ("..", "File"),
            (".hidden", "hidden"),
            ("", "File"),
            ("a\0b\n.txt", "ab.txt"),
            ("x\u{202e}gpj.exe", "xgpj.exe"),
            ("12:30.mov", "12-30.mov"),
            ("Grüße 🎉.heic", "Grüße 🎉.heic"),
        ] {
            assert_eq!(safe_name(given), want, "{given:?}");
        }
        let long = safe_name(&format!("{}.jpeg", "ü".repeat(400)));
        assert!(long.len() <= MAX_NAME && long.ends_with(".jpeg"));
        assert!(safe_name(&format!("a.{}", "b".repeat(400))).len() <= MAX_NAME);
    }

    #[test]
    fn free_names() {
        assert_eq!(free_name("a.jpg", 1), "a.jpg");
        assert_eq!(free_name("a.jpg", 2), "a 2.jpg");
        assert_eq!(free_name("README", 3), "README 3");
    }

    #[test]
    fn ranges() {
        assert_eq!(parse_range("bytes=0-1", 10), Ok(Some((0, 2))));
        assert_eq!(parse_range("bytes=5-", 10), Ok(Some((5, 10))));
        assert_eq!(parse_range("bytes=-3", 10), Ok(Some((7, 10))));
        assert_eq!(parse_range("bytes=0-99", 10), Ok(Some((0, 10))));
        assert_eq!(parse_range("bytes=10-", 10), Err(()));
        assert_eq!(parse_range("bytes=0-", 0), Err(()));
        assert_eq!(parse_range("bytes=0-1,4-5", 10), Ok(None));
        assert_eq!(parse_range("items=0-1", 10), Ok(None));
        assert_eq!(parse_range("bytes=0-18446744073709551615", 10), Ok(Some((0, 10))));
    }

    #[test]
    fn links() {
        let a = |u: &str| format!("<a href=\"{u}\" target=_blank rel=\"noopener noreferrer\">{u}</a>");
        assert_eq!(with_links("see https://a.example/x, ok"), format!("see {}, ok", a("https://a.example/x")));
        assert_eq!(with_links("http://a.example\nhttps://b.example"), format!("{}\n{}", a("http://a.example"), a("https://b.example")));
        assert_eq!(with_links("https://a.example/?x=1&y='2"), a("https://a.example/?x=1&amp;y=&#39;2"));
        assert_eq!(with_links("https://a.example/\"onclick=x"), format!("{}&quot;onclick=x", a("https://a.example/")));
        assert_eq!(with_links("javascript:alert(1) <b> http://"), "javascript:alert(1) &lt;b&gt; http://");
        assert_eq!(with_links("https://... ü"), "https://... ü");
    }

    #[test]
    fn coding() {
        assert_eq!(decode(&encode("a b/ü%.jpg")).as_deref(), Some("a b/ü%.jpg"));
        assert_eq!(decode("%zz"), None);
        assert_eq!(decode("%f"), None);
        assert_eq!(decode("%ff"), None);
        assert_eq!(escape("<a href=\"x\">'&"), "&lt;a href=&quot;x&quot;&gt;&#39;&amp;");
        assert_eq!(query_value("x=1&code=12+3", "code").as_deref(), Some("12 3"));
    }
}
