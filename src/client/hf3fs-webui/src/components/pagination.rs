use std::collections::HashMap;

pub struct Pagination {
    pub page: usize,
    pub per_page: usize,
    pub total: usize,
}

impl Pagination {
    pub fn from_params(params: &HashMap<String, String>, total: usize) -> Self {
        let page = params
            .get("page")
            .and_then(|v| v.parse::<usize>().ok())
            .unwrap_or(1)
            .max(1);
        let per_page = params
            .get("per_page")
            .and_then(|v| v.parse::<usize>().ok())
            .unwrap_or(100)
            .clamp(10, 1000);
        Pagination {
            page,
            per_page,
            total,
        }
    }

    pub fn from_params_prefixed(
        params: &HashMap<String, String>,
        total: usize,
        prefix: &str,
    ) -> Self {
        let page = params
            .get(&format!("{prefix}page"))
            .and_then(|v| v.parse::<usize>().ok())
            .unwrap_or(1)
            .max(1);
        let per_page = params
            .get(&format!("{prefix}per_page"))
            .and_then(|v| v.parse::<usize>().ok())
            .unwrap_or(50)
            .clamp(10, 1000);
        Pagination {
            page,
            per_page,
            total,
        }
    }

    pub fn total_pages(&self) -> usize {
        if self.total == 0 {
            1
        } else {
            self.total.div_ceil(self.per_page)
        }
    }

    pub fn offset(&self) -> usize {
        (self.page - 1) * self.per_page
    }

    pub fn render(&self, base_url: &str, extra_params: &str) -> String {
        self.render_impl(base_url, extra_params, "page", "per_page")
    }

    pub fn render_prefixed(&self, base_url: &str, extra_params: &str, prefix: &str) -> String {
        let page_key = format!("{prefix}page");
        let per_page_key = format!("{prefix}per_page");
        self.render_impl(base_url, extra_params, &page_key, &per_page_key)
    }

    fn render_impl(
        &self,
        base_url: &str,
        extra_params: &str,
        page_key: &str,
        per_page_key: &str,
    ) -> String {
        let total_pages = self.total_pages();
        let sep = if extra_params.is_empty() { "" } else { "&" };

        let make_link = |p: usize, label: &str, class: &str| -> String {
            let cls = if class.is_empty() {
                String::new()
            } else {
                format!(r#" class="{class}""#)
            };
            format!(
                r#"<a href="{base_url}?{page_key}={p}&{per_page_key}={pp}{sep}{extra_params}"{cls}>{label}</a>"#,
                pp = self.per_page,
            )
        };

        let mut parts = Vec::new();

        // Previous
        if self.page > 1 {
            parts.push(make_link(self.page - 1, "Previous", ""));
        } else {
            parts.push(r#"<span class="disabled">Previous</span>"#.to_string());
        }

        // Build page number set: always include first, last, and window around current
        let window = 2usize;
        let mut page_nums: Vec<usize> = Vec::new();
        page_nums.push(1);
        let win_start = if self.page > window {
            self.page - window
        } else {
            1
        };
        let win_end = (self.page + window).min(total_pages);
        for p in win_start..=win_end {
            page_nums.push(p);
        }
        page_nums.push(total_pages);
        page_nums.sort();
        page_nums.dedup();

        let mut prev_page: usize = 0;
        for &p in &page_nums {
            if p <= prev_page {
                continue;
            }
            if prev_page > 0 && p > prev_page + 1 {
                parts.push(r#"<span class="ellipsis">...</span>"#.to_string());
            }
            if p == self.page {
                parts.push(format!(r#"<span class="current">{p}</span>"#));
            } else {
                let label = p.to_string();
                parts.push(make_link(p, &label, ""));
            }
            prev_page = p;
        }

        // Next
        if self.page < total_pages {
            parts.push(make_link(self.page + 1, "Next", ""));
        } else {
            parts.push(r#"<span class="disabled">Next</span>"#.to_string());
        }

        format!(r#"<div class="pagination">{}</div>"#, parts.join("\n"))
    }
}
