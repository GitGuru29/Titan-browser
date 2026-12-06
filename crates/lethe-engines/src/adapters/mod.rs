//! Engine adapters. One module per upstream engine.

mod duckduckgo;
mod mock;

pub use duckduckgo::DuckDuckGoEngine;
pub use mock::MockEngine;
