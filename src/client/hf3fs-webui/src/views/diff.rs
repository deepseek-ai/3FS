/// Line-level diff for config comparison.
/// Produces a unified-style list of diff hunks suitable for side-by-side or
/// inline rendering.

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum DiffTag {
    Equal,
    Delete, // only in left
    Insert, // only in right
}

#[derive(Debug, Clone)]
pub struct DiffLine {
    pub tag: DiffTag,
    pub left_num: Option<usize>,  // 1-based line number in left
    pub right_num: Option<usize>, // 1-based line number in right
    pub text: String,
}

/// Compute a line-level diff between `left` and `right` text.
/// Uses a simple LCS algorithm (O(n*m) space, acceptable for config files).
pub fn diff_lines(left: &str, right: &str) -> Vec<DiffLine> {
    let left_lines: Vec<&str> = left.lines().collect();
    let right_lines: Vec<&str> = right.lines().collect();
    let n = left_lines.len();
    let m = right_lines.len();

    // LCS table
    let mut dp = vec![vec![0u32; m + 1]; n + 1];
    for i in (0..n).rev() {
        for j in (0..m).rev() {
            if left_lines[i] == right_lines[j] {
                dp[i][j] = dp[i + 1][j + 1] + 1;
            } else {
                dp[i][j] = dp[i + 1][j].max(dp[i][j + 1]);
            }
        }
    }

    // Walk the LCS table to produce diff lines
    let mut result = Vec::new();
    let mut i = 0;
    let mut j = 0;
    let mut left_num = 1usize;
    let mut right_num = 1usize;

    while i < n || j < m {
        if i < n && j < m && left_lines[i] == right_lines[j] {
            result.push(DiffLine {
                tag: DiffTag::Equal,
                left_num: Some(left_num),
                right_num: Some(right_num),
                text: left_lines[i].to_string(),
            });
            i += 1;
            j += 1;
            left_num += 1;
            right_num += 1;
        } else if i < n && (j >= m || dp[i + 1][j] >= dp[i][j + 1]) {
            // Prefer Delete (left/old) before Insert (right/new) so that
            // removed lines appear above added lines, matching standard
            // diff convention.
            result.push(DiffLine {
                tag: DiffTag::Delete,
                left_num: Some(left_num),
                right_num: None,
                text: left_lines[i].to_string(),
            });
            i += 1;
            left_num += 1;
        } else if j < m {
            result.push(DiffLine {
                tag: DiffTag::Insert,
                left_num: None,
                right_num: Some(right_num),
                text: right_lines[j].to_string(),
            });
            j += 1;
            right_num += 1;
        }
    }

    result
}
