//! Persistent file-layout mapping shared by Rust clients and the WebUI.
use crate::types::InodeLayout;

/// ReqBase::clientFeatures bit 0; keep in sync with C++ ClientFeature.
pub const PROGRESSIVE_STRIPE_LAYOUT: u8 = 1 << 0;

impl InodeLayout {
    /// Slot in the file's fixed chain order for a global chunk index.
    /// Widths grow 1,G,G²,...W. Stage [Q*A,Q*B) rotates over slots [A,B).
    /// After Q*W chunks every chain rotates. Existing chunks never move.
    pub fn chain_slot(&self, chunk: u64) -> Result<usize, String> {
        let width = u64::from(self.stripe_size);
        let quota = u64::from(self.stripe_quota_chunks);
        let growth = u64::from(self.stripe_growth_factor);
        if width == 0 {
            return Err("stripeSize is zero".into());
        }
        let force_disable = quota == 255 && growth == 255;
        if (quota == 255) != (growth == 255) || (quota == 0) != (growth == 0) || growth == 1 {
            return Err(
                "stripe quota/growth must be (0,0), (255,255), or Q=1..254,G=2..254".into(),
            );
        }
        if quota == 0 || force_disable {
            return Ok((chunk % width) as usize);
        }
        let full = quota * width;
        if chunk >= full {
            return Ok(((chunk - full) % width) as usize);
        }
        let (mut previous, mut current) = (0, 1);
        while chunk >= quota * current {
            previous = current;
            current = width.min(current * growth);
        }
        Ok((previous + (chunk - quota * previous) % (current - previous)) as usize)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn legacy_missing_fields_and_invalid_pairs() {
        let legacy: InodeLayout = serde_json::from_str(r#"{"stripeSize":200}"#).unwrap();
        assert_eq!(
            legacy.chain_slot(u64::MAX).unwrap(),
            (u64::MAX % 200) as usize
        );
        for (quota, growth) in [
            (0, 4),
            (8, 0),
            (8, 1),
            (255, 0),
            (0, 255),
            (255, 4),
            (8, 255),
        ] {
            let layout = InodeLayout {
                stripe_quota_chunks: quota,
                stripe_growth_factor: growth,
                ..legacy.clone()
            };
            assert!(layout.chain_slot(0).is_err());
        }
        assert!(InodeLayout::default().chain_slot(0).is_err());
    }

    #[test]
    fn force_disable_policy_uses_legacy_mapping() {
        let layout = InodeLayout {
            stripe_size: 200,
            stripe_quota_chunks: 255,
            stripe_growth_factor: 255,
            ..Default::default()
        };
        for chunk in [0, 8, 127, 512, 1600, u64::MAX] {
            assert_eq!(layout.chain_slot(chunk).unwrap(), (chunk % 200) as usize);
        }
    }

    #[test]
    fn stages_balance_for_arbitrary_widths_and_extreme_parameters() {
        for width in [1, 2, 3, 4, 5, 17, 64, 199, 200, 256] {
            for quota in [1, 8, 254] {
                for growth in [2, 3, 4, 254] {
                    let layout = InodeLayout {
                        stripe_size: width,
                        stripe_quota_chunks: quota,
                        stripe_growth_factor: growth,
                        ..Default::default()
                    };
                    let full = u64::from(width) * u64::from(quota);
                    let mut counts = vec![0_u32; width as usize];
                    for chunk in 0..full {
                        counts[layout.chain_slot(chunk).unwrap()] += 1;
                    }
                    assert!(counts.iter().all(|&n| n == u32::from(quota)));
                    for chunk in [full, full + 1, u64::from(u32::MAX), u64::MAX] {
                        assert_eq!(
                            layout.chain_slot(chunk).unwrap(),
                            ((chunk - full) % u64::from(width)) as usize
                        );
                    }
                }
            }
        }
    }
}
