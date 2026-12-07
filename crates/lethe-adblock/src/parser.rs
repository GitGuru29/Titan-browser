//! Lightweight parser and matcher for EasyList/ABP and hosts-file rules.

use std::collections::HashSet;

#[derive(Debug, Clone)]
pub(crate) struct PatternRule {
    pub raw: String,
    pub host_suffix: Option<String>,
    pub anchor_start: bool,
    pub anchor_end: bool,
    pub segments: Vec<String>,
    pub trailing_sep: bool,
    pub important: bool,
    pub domains: Vec<String>,
    pub excluded_domains: Vec<String>,
}

#[derive(Debug, Default)]
pub(crate) struct ParsedRules {
    pub block_domains: HashSet<Box<str>>,
    pub important_domains: HashSet<Box<str>>,
    pub allow_domains: HashSet<Box<str>>,
    pub block_patterns: Vec<PatternRule>,
    pub allow_patterns: Vec<PatternRule>,
    pub total_added: usize,
}

impl ParsedRules {
    pub fn ingest(&mut self, text: &str) -> usize {
        let mut added = 0usize;
        for line in text.lines() {
            if self.ingest_line(line) {
                added += 1;
            }
        }
        self.total_added += added;
        added
    }

    fn ingest_line(&mut self, raw_line: &str) -> bool {
        let line = raw_line.trim();
        if line.is_empty()
            || line.starts_with('!')
            || line.starts_with('#')
            || line.starts_with('[')
        {
            return false;
        }
        // Skip cosmetic/element-hiding rules (`##`, `#@#`, `#?#`, `#$#`, etc.).
        if is_cosmetic_rule(line) {
            return false;
        }

        // Hosts-file entry: `0.0.0.0 ad.example.com` or `127.0.0.1 tracker.example`
        if let Some(hosts) = parse_hosts_line(line) {
            let mut count = 0;
            for host in hosts {
                if self.block_domains.insert(host.into_boxed_str()) {
                    count += 1;
                }
            }
            return count > 0;
        }

        let (is_exception, body) = if let Some(rest) = line.strip_prefix("@@") {
            (true, rest.trim())
        } else {
            (false, line)
        };
        if body.is_empty() {
            return false;
        }

        let (pattern_part, options_part) = split_options(body);
        if pattern_part.is_empty() {
            return false;
        }
        let opts = parse_options(options_part);
        if opts.unsupported_negated_script_only {
            return false;
        }

        // Fast-path pure domain rules: `||example.com^` or `||example.com` (no path/wildcards/domain restrictions).
        if opts.domains.is_empty() && opts.excluded_domains.is_empty() {
            if let Some(domain) = parse_pure_domain_rule(pattern_part) {
                if is_exception {
                    return self.allow_domains.insert(domain.into_boxed_str());
                } else if opts.important {
                    return self.important_domains.insert(domain.into_boxed_str());
                } else {
                    return self.block_domains.insert(domain.into_boxed_str());
                }
            }
        }

        let Some(rule) = compile_pattern_rule(line, pattern_part, opts) else {
            return false;
        };
        if is_exception {
            self.allow_patterns.push(rule);
        } else {
            self.block_patterns.push(rule);
        }
        true
    }
}

fn is_cosmetic_rule(line: &str) -> bool {
    line.contains("##")
        || line.contains("#@#")
        || line.contains("#?#")
        || line.contains("#$#")
        || line.contains("#@$#")
}

fn parse_hosts_line(line: &str) -> Option<Vec<String>> {
    // Strip inline `#` comment.
    let without_comment = line.split('#').next()?.trim();
    let mut parts = without_comment.split_whitespace();
    let ip = parts.next()?;
    if !matches!(ip, "0.0.0.0" | "127.0.0.1" | "::1" | "::") {
        return None;
    }

    let hosts: Vec<String> = parts
        .map(|h| h.trim().trim_end_matches('.').to_ascii_lowercase())
        .filter(|h| !h.is_empty() && !is_loopback_name(h) && is_valid_host_token(h))
        .collect();
    if hosts.is_empty() {
        None
    } else {
        Some(hosts)
    }
}

fn is_loopback_name(host: &str) -> bool {
    matches!(
        host,
        "localhost"
            | "localhost.localdomain"
            | "local"
            | "broadcasthost"
            | "ip6-localhost"
            | "ip6-loopback"
            | "0.0.0.0"
    )
}

fn is_valid_host_token(s: &str) -> bool {
    !s.is_empty()
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b'_'))
}

fn split_options(body: &str) -> (&str, Option<&str>) {
    // Options appear after the last `$` when followed by ASCII option tokens.
    let Some(idx) = body.rfind('$') else {
        return (body, None);
    };
    let candidate = &body[idx + 1..];
    if candidate.is_empty() || candidate.contains('/') {
        return (body, None);
    }
    (&body[..idx], Some(candidate))
}

#[derive(Default)]
struct RuleOptions {
    important: bool,
    domains: Vec<String>,
    excluded_domains: Vec<String>,
    unsupported_negated_script_only: bool,
}

fn parse_options(raw: Option<&str>) -> RuleOptions {
    let mut opts = RuleOptions::default();
    let Some(raw) = raw else {
        return opts;
    };
    for token in raw.split(',').map(str::trim).filter(|t| !t.is_empty()) {
        let lower = token.to_ascii_lowercase();
        if lower == "important" {
            opts.important = true;
        } else if let Some(list) = lower.strip_prefix("domain=") {
            for d in list.split('|').map(str::trim).filter(|s| !s.is_empty()) {
                if let Some(neg) = d.strip_prefix('~') {
                    opts.excluded_domains.push(neg.to_string());
                } else {
                    opts.domains.push(d.to_string());
                }
            }
        } else if matches!(lower.as_str(), "popup" | "csp" | "redirect") {
            opts.unsupported_negated_script_only = true;
        }
    }
    opts
}

fn parse_pure_domain_rule(pattern: &str) -> Option<String> {
    let rest = pattern.strip_prefix("||")?;
    let domain = rest.strip_suffix('^').unwrap_or(rest);
    if domain.contains('/') || domain.contains('*') || domain.contains('^') || domain.contains('|') {
        return None;
    }
    let clean = domain.trim().trim_end_matches('.').to_ascii_lowercase();
    if is_valid_host_token(&clean) && clean.contains('.') {
        Some(clean)
    } else {
        None
    }
}

fn compile_pattern_rule(
    raw: &str,
    pattern: &str,
    opts: RuleOptions,
) -> Option<PatternRule> {
    let mut pat = pattern.trim();
    let mut host_suffix: Option<String> = None;
    let mut anchor_start = false;
    let mut anchor_end = false;

    if let Some(rest) = pat.strip_prefix("||") {
        // Extract domain prefix before `/`, `*`, or `^`.
        let split_pos = rest
            .find(['/', '*', '^'])
            .unwrap_or(rest.len());
        let host = rest[..split_pos].trim_end_matches('.').to_ascii_lowercase();
        if !host.is_empty() && is_valid_host_token(&host) {
            host_suffix = Some(host);
            pat = &rest[split_pos..];
            if pat.starts_with('^') {
                pat = &pat[1..];
            }
        } else {
            pat = rest;
        }
    } else if let Some(rest) = pat.strip_prefix('|') {
        anchor_start = true;
        pat = rest;
    }

    if let Some(rest) = pat.strip_suffix('|') {
        anchor_end = true;
        pat = rest;
    }

    let trailing_sep = pat.ends_with('^');
    let pat_clean = pat.strip_suffix('^').unwrap_or(pat);

    let segments: Vec<String> = pat_clean
        .split('*')
        .map(|s| s.to_ascii_lowercase())
        .filter(|s| !s.is_empty())
        .collect();

    if host_suffix.is_none() && segments.is_empty() {
        return None;
    }

    Some(PatternRule {
        raw: raw.to_string(),
        host_suffix,
        anchor_start,
        anchor_end,
        segments,
        trailing_sep,
        important: opts.important,
        domains: opts.domains,
        excluded_domains: opts.excluded_domains,
    })
}

impl PatternRule {
    pub fn matches(&self, url_lower: &str, host: &str, path_and_query: &str) -> bool {
        if !self.domains.is_empty()
            && !self
                .domains
                .iter()
                .any(|d| host_matches_suffix(host, d))
        {
            return false;
        }
        if self
            .excluded_domains
            .iter()
            .any(|d| host_matches_suffix(host, d))
        {
            return false;
        }

        let target = if let Some(suffix) = &self.host_suffix {
            if !host_matches_suffix(host, suffix) {
                return false;
            }
            path_and_query
        } else {
            url_lower
        };

        if self.segments.is_empty() {
            return true;
        }

        let mut pos = 0usize;
        for (idx, seg) in self.segments.iter().enumerate() {
            // Note: `compile_pattern_rule` drops empty segments from `*`, so
            // `anchor_start` checks offset 0 on the first segment when `host_suffix` is None.
            if idx == 0 && (self.anchor_start || self.host_suffix.is_some()) {
                if !target.starts_with(seg.as_str()) {
                    return false;
                }
                pos = seg.len();
            } else {
                let Some(found) = target[pos..].find(seg.as_str()) else {
                    return false;
                };
                pos += found + seg.len();
            }
        }

        if self.anchor_end && pos != target.len() {
            return false;
        }
        if self.trailing_sep {
            if let Some(next) = target[pos..].chars().next() {
                if !is_separator(next) {
                    return false;
                }
            }
        }

        true
    }
}

pub(crate) fn host_matches_suffix(host: &str, suffix: &str) -> bool {
    if host == suffix {
        return true;
    }
    host.len() > suffix.len()
        && host.ends_with(suffix)
        && host.as_bytes()[host.len() - suffix.len() - 1] == b'.'
}

fn is_separator(ch: char) -> bool {
    !ch.is_ascii_alphanumeric() && !matches!(ch, '_' | '-' | '.' | '%')
}
