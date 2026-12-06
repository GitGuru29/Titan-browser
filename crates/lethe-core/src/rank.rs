//! Result fusion: canonicalization, deduplication, Reciprocal Rank Fusion and
//! per-host diversity.

use std::cmp::Ordering;
use std::collections::HashMap;

use crate::types::{FusedHit, RawHit, SourceRank};

/// Standard RRF constant.
const RRF_K: f32 = 60.0;

/// Default cap on how many results a single host may contribute to the final list.
pub const DEFAULT_PER_HOST_CAP: usize = 3;

struct Group {
    hit: RawHit,
    score: f32,
    best_rank: u16,
    sources: Vec<SourceRank>,
}

/// Fuse raw hits from multiple engines into a single ranked list.
///
/// * exact duplicates are merged by canonical URL,
/// * each occurrence contributes `weight / (K + rank)`,
/// * ties break deterministically,
/// * at most `per_host_cap` results per host (0 = unlimited).
pub fn fuse(
    hits: Vec<RawHit>,
    weights: &HashMap<String, f32>,
    per_host_cap: usize,
) -> Vec<FusedHit> {
    let mut groups: HashMap<String, Group> = HashMap::new();
    let mut order: Vec<String> = Vec::new();

    for hit in hits {
        let key = lethe_privacy::normalize_for_dedup(&hit.url);
        let weight = *weights.get(&hit.engine).unwrap_or(&1.0);
        let contribution = weight * (1.0 / (RRF_K + hit.rank as f32));

        match groups.get_mut(&key) {
            Some(group) => {
                group.score += contribution;
                if hit.rank < group.best_rank {
                    group.best_rank = hit.rank;
                    group.hit.url = hit.url.clone();
                    group.hit.title = hit.title.clone();
                }
                if hit.snippet.len() > group.hit.snippet.len() {
                    group.hit.snippet = hit.snippet.clone();
                }
                group.sources.push(SourceRank {
                    engine: hit.engine.clone(),
                    rank: hit.rank,
                });
            }
            None => {
                order.push(key.clone());
                groups.insert(
                    key,
                    Group {
                        score: contribution,
                        best_rank: hit.rank,
                        sources: vec![SourceRank {
                            engine: hit.engine.clone(),
                            rank: hit.rank,
                        }],
                        hit,
                    },
                );
            }
        }
    }

    let mut fused: Vec<FusedHit> = order
        .into_iter()
        .filter_map(|key| groups.remove(&key))
        .map(|group| {
            let display_url = lethe_privacy::strip_tracking_params(&group.hit.url);
            FusedHit {
                url: group.hit.url,
                display_url,
                title: group.hit.title,
                snippet: group.hit.snippet,
                score: group.score,
                sources: group.sources,
            }
        })
        .collect();

    fused.sort_by(|a, b| {
        b.score
            .partial_cmp(&a.score)
            .unwrap_or(Ordering::Equal)
            .then_with(|| {
                let a_rank = a.sources.iter().map(|s| s.rank).min().unwrap_or(u16::MAX);
                let b_rank = b.sources.iter().map(|s| s.rank).min().unwrap_or(u16::MAX);
                a_rank.cmp(&b_rank)
            })
            .then_with(|| a.url.cmp(&b.url))
    });

    if per_host_cap == 0 {
        return fused;
    }

    let mut per_host: HashMap<String, usize> = HashMap::new();
    fused
        .into_iter()
        .filter(|hit| {
            let Some(host) = lethe_privacy::host_of(&hit.url) else {
                return true;
            };
            let count = per_host.entry(host).or_insert(0);
            if *count >= per_host_cap {
                false
            } else {
                *count += 1;
                true
            }
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hit(url: &str, engine: &str, rank: u16) -> RawHit {
        RawHit {
            url: url.into(),
            title: format!("{engine} {rank}"),
            snippet: "snippet".into(),
            rank,
            engine: engine.into(),
        }
    }

    #[test]
    fn merges_duplicates_and_sums_scores() {
        let weights = HashMap::from([("a".to_string(), 1.0), ("b".to_string(), 1.0)]);
        let hits = vec![
            hit("https://example.com/x", "a", 1),
            hit("https://www.example.com/x?utm_source=z", "b", 2),
            hit("https://other.com/y", "a", 2),
        ];
        let fused = fuse(hits, &weights, 0);
        assert_eq!(fused.len(), 2);
        let top = &fused[0];
        assert_eq!(
            lethe_privacy::host_of(&top.url).as_deref(),
            Some("example.com")
        );
        assert_eq!(top.sources.len(), 2);
        // got contributions from both engines, rank 1 and rank 2.
        let expected = 1.0 / 61.0 + 1.0 / 62.0;
        assert!((top.score - expected).abs() < 1e-5);
    }

    #[test]
    fn higher_rank_from_heavier_engine_wins() {
        let weights = HashMap::from([("light".to_string(), 0.5), ("heavy".to_string(), 2.0)]);
        let hits = vec![
            hit("https://a.com/1", "light", 1),
            hit("https://b.com/1", "heavy", 1),
        ];
        let fused = fuse(hits, &weights, 0);
        assert_eq!(fused[0].url, "https://b.com/1");
    }

    #[test]
    fn per_host_cap_applies() {
        let weights = HashMap::from([("a".to_string(), 1.0)]);
        let hits = vec![
            hit("https://same.com/1", "a", 1),
            hit("https://same.com/2", "a", 2),
            hit("https://same.com/3", "a", 3),
            hit("https://same.com/4", "a", 4),
        ];
        let fused = fuse(hits, &weights, 2);
        assert_eq!(fused.len(), 2);
    }

    #[test]
    fn is_deterministic() {
        let weights = HashMap::from([("a".to_string(), 1.0)]);
        let hits = vec![hit("https://b.com/", "a", 1), hit("https://a.com/", "a", 1)];
        let first = fuse(hits.clone(), &weights, 0);
        let second = fuse(hits, &weights, 0);
        assert_eq!(first[0].url, second[0].url);
    }
}
