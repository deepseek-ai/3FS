//! Hash collections for the engine's in-memory hot paths.

use foldhash::fast::RandomState;

pub type FastHashMap<K, V> = std::collections::HashMap<K, V, RandomState>;
pub type FastHashSet<T> = std::collections::HashSet<T, RandomState>;
pub type FastDashMap<K, V> = dashmap::DashMap<K, V, RandomState>;

pub use foldhash::{HashMapExt, HashSetExt};
