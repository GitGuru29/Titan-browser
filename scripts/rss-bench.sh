#!/usr/bin/env bash
# Run the M5 memory/RSS & concurrent load regression harness in release mode.
set -euo pipefail

cd "$(dirname "$0")/.."
cargo test --release --test rss_harness -- --nocapture
