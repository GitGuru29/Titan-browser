//! Engine adapters. One module per upstream engine.

mod duckduckgo;
mod mock;
mod searxng;

pub use duckduckgo::DuckDuckGoEngine;
pub use mock::MockEngine;
pub use searxng::SearxngEngine;
