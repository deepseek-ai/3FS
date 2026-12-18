/// Pure-Rust implementation of `std::mt19937_64` (the 64-bit Mersenne Twister
/// used by the C++ standard library).
pub struct Mt19937_64 {
    mt: [u64; 312],
    mti: usize,
}

impl Mt19937_64 {
    const NN: usize = 312;
    const MM: usize = 156;
    const MATRIX_A: u64 = 0xB5026F5AA96619E9;
    const UM: u64 = 0xFFFFFFFF80000000; // most significant 33 bits
    const LM: u64 = 0x7FFFFFFF; // least significant 31 bits

    pub fn new(seed: u64) -> Self {
        let mut mt = [0u64; 312];
        mt[0] = seed;
        for i in 1..Self::NN {
            mt[i] = 6364136223846793005u64
                .wrapping_mul(mt[i - 1] ^ (mt[i - 1] >> 62))
                .wrapping_add(i as u64);
        }
        Self { mt, mti: Self::NN }
    }

    #[allow(clippy::should_implement_trait)]
    pub fn next(&mut self) -> u64 {
        let mag01: [u64; 2] = [0, Self::MATRIX_A];
        if self.mti >= Self::NN {
            for kk in 0..Self::NN - Self::MM {
                let x = (self.mt[kk] & Self::UM) | (self.mt[kk + 1] & Self::LM);
                self.mt[kk] = self.mt[kk + Self::MM] ^ (x >> 1) ^ mag01[(x & 1) as usize];
            }
            for kk in Self::NN - Self::MM..Self::NN - 1 {
                let x = (self.mt[kk] & Self::UM) | (self.mt[kk + 1] & Self::LM);
                self.mt[kk] =
                    self.mt[kk + Self::MM - Self::NN] ^ (x >> 1) ^ mag01[(x & 1) as usize];
            }
            let x = (self.mt[Self::NN - 1] & Self::UM) | (self.mt[0] & Self::LM);
            self.mt[Self::NN - 1] = self.mt[Self::MM - 1] ^ (x >> 1) ^ mag01[(x & 1) as usize];
            self.mti = 0;
        }
        let mut y = self.mt[self.mti];
        self.mti += 1;
        y ^= (y >> 29) & 0x5555555555555555;
        y ^= (y << 17) & 0x71D67FFFEDA60000;
        y ^= (y << 37) & 0xFFF7EEE000000000;
        y ^= y >> 43;
        y
    }
}

/// GCC 10 rejection-sampling uniform_int for range [a, b_inclusive].
fn gcc10_uniform_int(a: u64, b_inclusive: u64, rng: &mut Mt19937_64) -> u64 {
    let urange = b_inclusive - a;
    let ret = if u64::MAX > urange {
        let uerange = urange + 1;
        let scaling = u64::MAX / uerange;
        let past = uerange * scaling;
        loop {
            let r = rng.next();
            if r < past {
                break r / scaling;
            }
        }
    } else {
        rng.next()
    };
    ret + a
}

/// Exact port of the GCC 10 / libstdc++ `std::shuffle` algorithm with
/// `std::mt19937_64`.
///
/// This is the shuffle used by `hf3fs` to expand a `ChainRange` inode layout
/// into an ordered list of chain indices.  The GCC 10 variant uses
/// rejection-sampling `uniform_int_distribution` (not the faster GCC 11 path).
pub fn gcc10_shuffle(vec: &mut [usize], seed: u64) {
    if vec.is_empty() {
        return;
    }
    let mut rng = Mt19937_64::new(seed);
    let n = vec.len();
    let mut i = 1usize;

    if n.is_multiple_of(2) {
        let j = gcc10_uniform_int(0, 1, &mut rng) as usize;
        vec.swap(i, j);
        i += 1;
    }

    while i < n {
        let swap_range = (i + 1) as u64; // i - first + 1, first = 0
        let b1 = swap_range + 1;
        let x = gcc10_uniform_int(0, swap_range * b1 - 1, &mut rng);
        let pos0 = (x / b1) as usize;
        let pos1 = (x % b1) as usize;
        vec.swap(i, pos0);
        i += 1;
        vec.swap(i, pos1);
        i += 1;
    }
}

/// Expand a `ChainRange` into an ordered slice of chain indices.
///
/// - `base_index`: first chain index (1-based, from the inode layout)
/// - `stripe_size`: number of chains in the stripe
/// - `seed`: MT19937-64 seed used by `hf3fs_shuffle`
///
/// Returns a vector of length `stripe_size` where `result[layout.chain_slot(chunk_num)?]`
/// gives the **1-based** chain index into the routing-info chain table.
pub fn expand_chain_range(base_index: usize, stripe_size: usize, seed: u64) -> Vec<usize> {
    let mut arr: Vec<usize> = (base_index..base_index + stripe_size).collect();
    gcc10_shuffle(&mut arr, seed);
    arr
}
