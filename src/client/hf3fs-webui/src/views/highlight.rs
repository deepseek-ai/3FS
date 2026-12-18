/// Server-side TOML syntax highlighter.
/// Converts raw TOML text to HTML with <span class="toml-xxx"> for syntax coloring.
pub fn highlight_toml(source: &str) -> String {
    let mut out = String::with_capacity(source.len() * 2);
    // Scan bytes, not `char`s: every delimiter below is ASCII, and an ASCII
    // byte never occurs inside a UTF-8 multi-byte sequence, so all slice
    // boundaries are `char` boundaries too. Config content is free-form and
    // may contain CJK comments, which `chars` indices would slice mid-`char`.
    let bytes = source.as_bytes();
    let len = bytes.len();
    let mut i = 0usize;

    while i < len {
        let byte = bytes[i];

        // Blank line
        if byte == b'\n' {
            out.push('\n');
            i += 1;
            continue;
        }

        // Comment line: # ...
        if byte == b'#' {
            let start = i;
            while i < len && bytes[i] != b'\n' {
                i += 1;
            }
            push_span(&mut out, "toml-comment", &source[start..i]);
            continue;
        }

        // Section header: [section] or [[array]]
        if byte == b'[' {
            let start = i;
            let double = i + 1 < len && bytes[i + 1] == b'[';
            if double {
                while i < len && bytes[i] != b'\n' {
                    i += 1;
                }
            } else {
                while i < len && bytes[i] != b']' {
                    i += 1;
                }
                if i < len {
                    i += 1; // closing ]
                }
            }
            push_span(&mut out, "toml-section", &source[start..i]);
            continue;
        }

        // Jinja template: {% ... %} or {{ ... }}
        if byte == b'{' {
            let is_jinja = i + 1 < len && (bytes[i + 1] == b'%' || bytes[i + 1] == b'{');
            if is_jinja {
                let start = i;
                while i < len && bytes[i] != b'\n' {
                    i += 1;
                }
                push_span(&mut out, "toml-jinja", &source[start..i]);
                continue;
            }
        }

        // Key = value line
        // Find the '=' separator
        let line_start = i;
        let mut eq_pos = None;
        let mut j = i;
        while j < len && bytes[j] != b'\n' {
            if bytes[j] == b'=' && eq_pos.is_none() {
                eq_pos = Some(j);
            }
            j += 1;
        }

        if let Some(eq) = eq_pos {
            // Key part (before =)
            let key = &source[line_start..eq].trim_end();
            if !key.is_empty() {
                push_span(&mut out, "toml-key", key);
            }
            // =
            out.push_str(r#"<span class="toml-eq">=</span>"#);

            // Value part (after =, before newline)
            let val_start = eq + 1;
            let val_raw = source[val_start..j].trim();
            if !val_raw.is_empty() {
                let cls = classify_toml_value(val_raw);
                push_span(&mut out, cls, val_raw);
            }
            i = j;
        } else {
            // Line without = (e.g., continuation or empty)
            out.push_str(&html_escape_highlight(&source[i..j]));
            i = j;
        }
    }

    out
}

/// Emit one highlighted token, HTML-escaping its text.
fn push_span(out: &mut String, class: &str, text: &str) {
    let escaped = html_escape_highlight(text);
    out.push_str(&format!(r#"<span class="{class}">{escaped}</span>"#));
}

/// Classify a TOML value token: string, number, boolean, or bare.
fn classify_toml_value(val: &str) -> &'static str {
    let first = val.chars().next().unwrap_or(' ');
    if first == '"' || first == '\'' {
        return "toml-string";
    }
    if first == '{' {
        return "toml-inline-table";
    }
    if first == '[' {
        return "toml-inline-array";
    }
    if val == "true" || val == "false" {
        return "toml-bool";
    }
    // Number: digits or starts with +/-/inf/nan
    let clean = val.trim_start_matches(&['+', '-'] as &[_]);
    if clean.starts_with(|c: char| c.is_ascii_digit()) || clean == "inf" || clean == "nan" {
        return "toml-number";
    }
    "toml-value"
}

/// Highlight a single line of TOML (for diff views).
pub fn highlight_toml_line(line: &str) -> String {
    highlight_toml(line)
}

fn html_escape_highlight(s: &str) -> String {
    s.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Config content is free-form: CJK comments must not slice mid-`char`
    /// (regression for a config page with CJK comments).
    #[test]
    fn highlights_multibyte_content() {
        let source = "# 配置示例：中文注释\n\
                      # 用于验证多字节内容不会在字符中间被截断。\n\
                      [client]\n\
                      default_timeout = '1s'\n\
                      名称 = \"中文值\"\n\
                      纯中文续行\n";
        let html = highlight_toml(source);
        assert!(html.contains(r#"<span class="toml-comment"># 配置示例：中文注释</span>"#));
        assert!(html.contains(r#"<span class="toml-section">[client]</span>"#));
        assert!(html.contains(r#"<span class="toml-key">名称</span>"#));
        assert!(html.contains(r#"<span class="toml-string">"中文值"</span>"#));
        assert!(html.contains("纯中文续行"));
    }

    /// The single-line entry point used by diff views shares the same scanner.
    #[test]
    fn highlights_multibyte_line() {
        let html = highlight_toml_line("# 中文注释示例");
        assert_eq!(html, r#"<span class="toml-comment"># 中文注释示例</span>"#);
    }

    /// Lines without `=` are emitted verbatim (escaped) instead of raw HTML.
    #[test]
    fn escapes_lines_without_separator() {
        let html = highlight_toml("<not> & escaped\n");
        assert_eq!(html, "&lt;not&gt; &amp; escaped\n");
    }
}
