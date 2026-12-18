#[cfg(target_os = "linux")]
#[used]
#[link_section = ".init_array"]
static RAISE_TEST_NOFILE_LIMIT: extern "C" fn() = raise_nofile_soft_limit;

#[cfg(target_os = "linux")]
extern "C" fn raise_nofile_soft_limit() {
    const PREFERRED_NOFILE: libc::rlim_t = 1_048_576;
    const FALLBACK_NOFILE: libc::rlim_t = 524_288;

    let mut limit = libc::rlimit {
        rlim_cur: 0,
        rlim_max: 0,
    };
    if unsafe { libc::getrlimit(libc::RLIMIT_NOFILE, &mut limit) } != 0 {
        return;
    }

    let hard = limit.rlim_max;
    if hard != libc::RLIM_INFINITY && limit.rlim_cur >= hard {
        return;
    }

    let candidates = if hard == libc::RLIM_INFINITY {
        [PREFERRED_NOFILE, FALLBACK_NOFILE, FALLBACK_NOFILE]
    } else {
        [hard.min(PREFERRED_NOFILE), hard.min(FALLBACK_NOFILE), hard]
    };

    for target in candidates {
        if target <= limit.rlim_cur {
            continue;
        }
        let next = libc::rlimit {
            rlim_cur: target,
            rlim_max: hard,
        };
        if unsafe { libc::setrlimit(libc::RLIMIT_NOFILE, &next) } == 0 {
            return;
        }
    }
}
