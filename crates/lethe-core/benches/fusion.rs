use std::collections::HashMap;

use criterion::{black_box, criterion_group, criterion_main, Criterion};
use lethe_core::rank::fuse;
use lethe_core::RawHit;

fn sample_hits() -> Vec<RawHit> {
    (0..200u32)
        .map(|i| RawHit {
            url: format!("https://site{}.example/path/{}", i % 50, i),
            title: format!("Result number {i}"),
            snippet: "A representative snippet with a handful of words in it.".to_string(),
            rank: (i % 20 + 1) as u16,
            engine: if i % 2 == 0 {
                "engine_a".to_string()
            } else {
                "engine_b".to_string()
            },
        })
        .collect()
}

fn bench_fuse(c: &mut Criterion) {
    let hits = sample_hits();
    let weights = HashMap::from([("engine_a".to_string(), 1.0), ("engine_b".to_string(), 0.8)]);

    c.bench_function("fuse_200_hits_dedup_rrf", |b| {
        b.iter(|| fuse(black_box(hits.clone()), black_box(&weights), 3))
    });
}

criterion_group!(benches, bench_fuse);
criterion_main!(benches);
