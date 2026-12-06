//! Engine adapters. One module per upstream engine.

mod brave;
pub(crate) mod common;
mod duckduckgo;
mod kagi;
mod marginalia;
mod mock;
mod mojeek;
mod searxng;
mod wikipedia;

pub use brave::BraveEngine;
pub use duckduckgo::DuckDuckGoEngine;
pub use kagi::KagiEngine;
pub use marginalia::MarginaliaEngine;
pub use mock::MockEngine;
pub use mojeek::MojeekEngine;
pub use searxng::SearxngEngine;
pub use wikipedia::WikipediaEngine;
