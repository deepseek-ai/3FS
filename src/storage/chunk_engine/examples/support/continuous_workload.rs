use std::{
    collections::VecDeque,
    sync::{Condvar, Mutex},
    time::{Duration, Instant},
};

/// Counts every reserved write until its committed chunk has been deleted.
pub struct Workload {
    limit: u64,
    state: Mutex<State>,
    has_work: Condvar,
    has_read_work: Condvar,
    has_capacity: Condvar,
    stopping: Condvar,
}

#[derive(Debug, Default)]
struct State {
    stopped: bool,
    next_ticket: u64,
    written: u64,
    deleted: u64,
    overwrites: u64,
    outstanding: u64,
    peak_outstanding: u64,
    committed: VecDeque<u64>,
}

#[derive(Clone, Copy, Debug)]
pub struct Snapshot {
    pub written: u64,
    pub deleted: u64,
    /// Successful in-place overwrites (prepare-then-overwrite mode only).
    pub overwrites: u64,
    pub outstanding: u64,
    pub peak_outstanding: u64,
    pub queued: usize,
}

impl Workload {
    pub fn new(limit: u64) -> Self {
        assert!(limit > 0, "the outstanding chunk limit must be positive");
        Self {
            limit,
            state: Mutex::new(State::default()),
            has_work: Condvar::new(),
            has_read_work: Condvar::new(),
            has_capacity: Condvar::new(),
            stopping: Condvar::new(),
        }
    }

    /// Reserve capacity before writing. A popped GC ticket still owns capacity.
    pub fn reserve(&self) -> anyhow::Result<Option<u64>> {
        self.reserve_inner(true)
    }

    /// Reserve immediately, allowing a worker to commit its pending batch when full.
    pub fn try_reserve(&self) -> anyhow::Result<Option<u64>> {
        self.reserve_inner(false)
    }

    fn reserve_inner(&self, wait: bool) -> anyhow::Result<Option<u64>> {
        let mut state = self.state.lock().unwrap();
        while !state.stopped && state.outstanding == self.limit {
            if !wait {
                return Ok(None);
            }
            state = self.has_capacity.wait(state).unwrap();
        }
        if state.stopped {
            return Ok(None);
        }
        let ticket = state.next_ticket;
        let next_ticket = ticket
            .checked_add(1)
            .ok_or_else(|| anyhow::anyhow!("chunk ID ticket space exhausted"))?;
        state.next_ticket = next_ticket;
        state.outstanding += 1;
        state.peak_outstanding = state.peak_outstanding.max(state.outstanding);
        Ok(Some(ticket))
    }

    /// Publish only after the write commits, including writes finishing at shutdown.
    #[cfg(test)]
    pub fn publish(&self, ticket: u64) {
        self.publish_batch(&[ticket]);
    }

    /// Publish a committed batch atomically, including batches finishing at shutdown.
    pub fn publish_batch(&self, tickets: &[u64]) {
        if tickets.is_empty() {
            return;
        }
        let mut state = self.state.lock().unwrap();
        state.committed.extend(tickets.iter().copied());
        state.written += tickets.len() as u64;
        self.has_work.notify_all();
        self.has_read_work.notify_all();
    }

    /// Count committed partial overwrites. The chunks were published during the
    /// prepare phase and stay readable, so this does not touch the read/GC queues.
    pub fn record_overwrites(&self, count: u64) {
        if count == 0 {
            return;
        }
        let mut state = self.state.lock().unwrap();
        state.overwrites += count;
    }

    /// Sample a committed chunk without claiming it or changing its capacity.
    /// GC may delete the sampled chunk after this method releases the lock.
    pub fn sample_for_read(&self, random: u64) -> Option<u64> {
        let mut state = self.state.lock().unwrap();
        while !state.stopped && state.committed.is_empty() {
            state = self.has_read_work.wait(state).unwrap();
        }
        if state.stopped {
            return None;
        }
        let index = (random % state.committed.len() as u64) as usize;
        Some(state.committed[index])
    }

    /// Claim a committed chunk for deletion without releasing its capacity.
    pub fn take(&self) -> Option<u64> {
        self.take_inner(true)
    }

    /// Claim immediately, allowing a collector to commit its pending batch when empty.
    pub fn try_take(&self) -> Option<u64> {
        self.take_inner(false)
    }

    fn take_inner(&self, wait: bool) -> Option<u64> {
        let mut state = self.state.lock().unwrap();
        while !state.stopped && state.committed.is_empty() {
            if !wait {
                return None;
            }
            state = self.has_work.wait(state).unwrap();
        }
        if state.stopped {
            return None;
        }
        state.committed.pop_front()
    }

    /// Release capacity only after deletion succeeds.
    #[cfg(test)]
    pub fn deleted(&self) {
        self.deleted_batch(1);
    }

    /// Release a successfully deleted batch atomically, including during shutdown.
    pub fn deleted_batch(&self, count: usize) {
        if count == 0 {
            return;
        }
        let mut state = self.state.lock().unwrap();
        assert!(
            state.outstanding >= count as u64,
            "deletion without enough outstanding chunks"
        );
        state.outstanding -= count as u64;
        state.deleted += count as u64;
        self.has_capacity.notify_all();
    }

    pub fn stop(&self) {
        // Teardown must wake waiters even if another thread panicked under the lock.
        let mut state = self.state.lock().unwrap_or_else(|error| error.into_inner());
        state.stopped = true;
        self.has_work.notify_all();
        self.has_read_work.notify_all();
        self.has_capacity.notify_all();
        self.stopping.notify_all();
    }

    pub fn is_stopped(&self) -> bool {
        self.state.lock().unwrap().stopped
    }

    /// Wait for shutdown or the full duration, ignoring unrelated queue wakeups.
    pub fn wait(&self, duration: Duration) -> bool {
        let started = Instant::now();
        let mut state = self.state.lock().unwrap();
        loop {
            if state.stopped {
                return true;
            }
            let remaining = duration.saturating_sub(started.elapsed());
            if remaining.is_zero() {
                return false;
            }
            let (next_state, _) = self.stopping.wait_timeout(state, remaining).unwrap();
            state = next_state;
        }
    }

    pub fn snapshot(&self) -> Snapshot {
        let state = self.state.lock().unwrap();
        Snapshot {
            written: state.written,
            deleted: state.deleted,
            overwrites: state.overwrites,
            outstanding: state.outstanding,
            peak_outstanding: state.peak_outstanding,
            queued: state.committed.len(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{
        sync::{mpsc, Arc, Barrier},
        thread,
    };

    #[test]
    fn capacity_covers_writes_and_claimed_deletions() {
        let workload = Arc::new(Workload::new(1));
        let first = workload.reserve().unwrap().unwrap();
        assert_eq!(workload.snapshot().outstanding, 1);
        assert_eq!(workload.snapshot().queued, 0);

        let (sender, receiver) = mpsc::channel();
        let writer = {
            let workload = workload.clone();
            thread::spawn(move || sender.send(workload.reserve().unwrap()).unwrap())
        };
        assert!(receiver.recv_timeout(Duration::from_millis(30)).is_err());
        workload.publish(first);
        assert_eq!(workload.take(), Some(first));
        assert_eq!(workload.snapshot().outstanding, 1);
        assert!(receiver.recv_timeout(Duration::from_millis(30)).is_err());

        workload.deleted();
        let second = receiver.recv_timeout(Duration::from_secs(2)).unwrap();
        assert_eq!(second, Some(first + 1));
        writer.join().unwrap();
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.peak_outstanding, 1);
        assert_eq!(snapshot.outstanding, 1);
        assert_eq!(snapshot.written, 1);
        assert_eq!(snapshot.deleted, 1);
    }

    #[test]
    fn reads_sample_committed_chunks_without_consuming_them() {
        let workload = Workload::new(3);
        let tickets: Vec<_> = (0..3)
            .map(|_| workload.reserve().unwrap().unwrap())
            .collect();
        for &ticket in &tickets {
            workload.publish(ticket);
        }
        for random in [0, 1, 2, 3, 4, u64::MAX] {
            assert_eq!(
                workload.sample_for_read(random),
                Some(tickets[(random % 3) as usize])
            );
        }
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.written, 3);
        assert_eq!(snapshot.deleted, 0);
        assert_eq!(snapshot.outstanding, 3);
        assert_eq!(snapshot.peak_outstanding, 3);
        assert_eq!(snapshot.queued, 3);
        for ticket in tickets {
            assert_eq!(workload.take(), Some(ticket));
            workload.deleted();
        }
        assert_eq!(workload.snapshot().outstanding, 0);
    }

    #[test]
    fn publish_wakes_all_waiting_readers() {
        let workload = Arc::new(Workload::new(1));
        let ticket = workload.reserve().unwrap().unwrap();
        let (sender, receiver) = mpsc::channel();
        let barrier = Arc::new(Barrier::new(4));
        let readers: Vec<_> = (0..3)
            .map(|random| {
                let workload = workload.clone();
                let sender = sender.clone();
                let barrier = barrier.clone();
                thread::spawn(move || {
                    barrier.wait();
                    sender.send(workload.sample_for_read(random)).unwrap();
                })
            })
            .collect();
        barrier.wait();
        assert!(receiver.recv_timeout(Duration::from_millis(30)).is_err());
        workload.publish(ticket);
        let results: Vec<_> = (0..3)
            .map(|_| receiver.recv_timeout(Duration::from_secs(2)))
            .collect();
        workload.stop();
        for reader in readers {
            reader.join().unwrap();
        }
        for result in results {
            assert_eq!(result.unwrap(), Some(ticket));
        }
        assert_eq!(workload.snapshot().queued, 1);
        assert!(workload.sample_for_read(0).is_none());
    }

    #[test]
    fn stop_wakes_producers_consumers_and_timers() {
        let workload = Arc::new(Workload::new(2));
        let ticket = workload.reserve().unwrap().unwrap();
        let deleting = workload.reserve().unwrap().unwrap();
        workload.publish(deleting);
        assert_eq!(workload.take(), Some(deleting));
        let barrier = Arc::new(Barrier::new(5));
        let producer = {
            let workload = workload.clone();
            let barrier = barrier.clone();
            thread::spawn(move || {
                barrier.wait();
                assert!(workload.reserve().unwrap().is_none());
            })
        };
        let consumer = {
            let workload = workload.clone();
            let barrier = barrier.clone();
            thread::spawn(move || {
                barrier.wait();
                assert!(workload.take().is_none());
            })
        };
        let timer = {
            let workload = workload.clone();
            let barrier = barrier.clone();
            thread::spawn(move || {
                barrier.wait();
                assert!(workload.wait(Duration::from_secs(30)));
            })
        };
        let reader = {
            let workload = workload.clone();
            let barrier = barrier.clone();
            thread::spawn(move || {
                barrier.wait();
                assert!(workload.sample_for_read(0).is_none());
            })
        };
        barrier.wait();
        workload.stop();
        producer.join().unwrap();
        consumer.join().unwrap();
        timer.join().unwrap();
        reader.join().unwrap();
        assert!(workload.is_stopped());

        // Already started operations may finish after shutdown was requested.
        workload.publish(ticket);
        workload.deleted();
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.written, 2);
        assert_eq!(snapshot.deleted, 1);
        assert_eq!(snapshot.outstanding, 1);
        assert_eq!(snapshot.queued, 1);
    }

    #[test]
    fn queue_notifications_do_not_shorten_or_extend_timer() {
        let workload = Arc::new(Workload::new(1));
        let notifier = {
            let workload = workload.clone();
            thread::spawn(move || {
                while let Some(ticket) = workload.reserve().unwrap() {
                    workload.publish(ticket);
                    if workload.take().is_none() {
                        break;
                    }
                    workload.deleted();
                    thread::sleep(Duration::from_millis(2));
                }
            })
        };
        let (sender, receiver) = mpsc::channel();
        let timer = {
            let workload = workload.clone();
            thread::spawn(move || {
                let started = Instant::now();
                let stopped = workload.wait(Duration::from_millis(80));
                sender.send((stopped, started.elapsed())).unwrap();
            })
        };
        let result = receiver.recv_timeout(Duration::from_secs(2));
        workload.stop();
        notifier.join().unwrap();
        timer.join().unwrap();
        let (stopped, elapsed) = result.unwrap();
        assert!(!stopped);
        assert!(elapsed >= Duration::from_millis(80));
    }

    #[test]
    fn concurrent_writers_and_collectors_respect_cap() {
        const WRITERS: usize = 4;
        const PER_WRITER: usize = 200;
        const LIMIT: u64 = 7;
        let workload = Arc::new(Workload::new(LIMIT));
        let (sender, receiver) = mpsc::channel();
        let collectors: Vec<_> = (0..3)
            .map(|_| {
                let workload = workload.clone();
                let sender = sender.clone();
                thread::spawn(move || {
                    while let Some(ticket) = workload.take() {
                        thread::yield_now();
                        workload.deleted();
                        sender.send(ticket).unwrap();
                    }
                })
            })
            .collect();
        let writers: Vec<_> = (0..WRITERS)
            .map(|_| {
                let workload = workload.clone();
                thread::spawn(move || {
                    for _ in 0..PER_WRITER {
                        let ticket = workload.reserve().unwrap().unwrap();
                        thread::yield_now();
                        workload.publish(ticket);
                    }
                })
            })
            .collect();

        let mut tickets = Vec::new();
        for _ in 0..WRITERS * PER_WRITER {
            tickets.push(receiver.recv_timeout(Duration::from_secs(5)).unwrap());
        }
        for writer in writers {
            writer.join().unwrap();
        }
        workload.stop();
        for collector in collectors {
            collector.join().unwrap();
        }
        tickets.sort_unstable();
        assert_eq!(
            tickets,
            (0..(WRITERS * PER_WRITER) as u64).collect::<Vec<_>>()
        );
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.written, (WRITERS * PER_WRITER) as u64);
        assert_eq!(snapshot.deleted, snapshot.written);
        assert_eq!(snapshot.outstanding, 0);
        assert_eq!(snapshot.queued, 0);
        assert!(snapshot.peak_outstanding <= LIMIT);
    }

    #[test]
    fn ticket_exhaustion_does_not_consume_capacity() {
        let workload = Workload::new(1);
        workload.state.lock().unwrap().next_ticket = u64::MAX;
        assert!(workload.reserve().is_err());
        assert!(workload.try_reserve().is_err());
        assert_eq!(workload.snapshot().outstanding, 0);
    }

    #[test]
    fn try_operations_return_without_waiting_for_capacity_or_work() {
        let workload = Arc::new(Workload::new(1));
        let ticket = workload.try_reserve().unwrap().unwrap();
        let (sender, receiver) = mpsc::channel();
        let worker = {
            let workload = workload.clone();
            thread::spawn(move || {
                sender
                    .send((workload.try_reserve().unwrap(), workload.try_take()))
                    .unwrap();
            })
        };
        let result = receiver.recv_timeout(Duration::from_secs(2));
        if result.is_err() {
            workload.stop();
        }
        worker.join().unwrap();
        assert_eq!(result.unwrap(), (None, None));

        workload.publish_batch(&[ticket]);
        assert_eq!(workload.try_take(), Some(ticket));
        assert_eq!(workload.try_reserve().unwrap(), None);
        workload.deleted_batch(1);
        assert_eq!(workload.try_reserve().unwrap(), Some(ticket + 1));
    }

    #[test]
    fn batches_wake_all_waiting_collectors_and_writers() {
        const COUNT: usize = 3;
        let workload = Arc::new(Workload::new(COUNT as u64));
        let tickets: Vec<_> = (0..COUNT)
            .map(|_| workload.reserve().unwrap().unwrap())
            .collect();
        let (sender, receiver) = mpsc::channel();
        let barrier = Arc::new(Barrier::new(COUNT + 1));
        let collectors: Vec<_> = (0..COUNT)
            .map(|_| {
                let workload = workload.clone();
                let sender = sender.clone();
                let barrier = barrier.clone();
                thread::spawn(move || {
                    barrier.wait();
                    sender.send(workload.take()).unwrap();
                })
            })
            .collect();
        barrier.wait();
        assert!(receiver.recv_timeout(Duration::from_millis(30)).is_err());
        workload.publish_batch(&tickets);
        let results: Vec<_> = (0..COUNT)
            .map(|_| receiver.recv_timeout(Duration::from_secs(2)))
            .collect();
        if results.iter().any(Result::is_err) {
            workload.stop();
        }
        for collector in collectors {
            collector.join().unwrap();
        }
        let mut claimed: Vec<_> = results.into_iter().map(|r| r.unwrap().unwrap()).collect();
        claimed.sort_unstable();
        assert_eq!(claimed, tickets);
        assert_eq!(workload.snapshot().outstanding, COUNT as u64);
        assert_eq!(workload.snapshot().written, COUNT as u64);
        assert_eq!(workload.snapshot().queued, 0);

        let writers: Vec<_> = (0..COUNT)
            .map(|_| {
                let workload = workload.clone();
                let sender = sender.clone();
                let barrier = barrier.clone();
                thread::spawn(move || {
                    barrier.wait();
                    sender.send(workload.reserve().unwrap()).unwrap();
                })
            })
            .collect();
        barrier.wait();
        assert!(receiver.recv_timeout(Duration::from_millis(30)).is_err());
        workload.deleted_batch(COUNT);
        let results: Vec<_> = (0..COUNT)
            .map(|_| receiver.recv_timeout(Duration::from_secs(2)))
            .collect();
        workload.stop();
        for writer in writers {
            writer.join().unwrap();
        }
        let mut reserved: Vec<_> = results.into_iter().map(|r| r.unwrap().unwrap()).collect();
        reserved.sort_unstable();
        assert_eq!(
            reserved,
            (COUNT as u64..2 * COUNT as u64).collect::<Vec<_>>()
        );
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.deleted, COUNT as u64);
        assert_eq!(snapshot.outstanding, COUNT as u64);
        assert_eq!(snapshot.peak_outstanding, COUNT as u64);
    }

    #[test]
    fn stopped_workload_finishes_batches_without_accepting_more_work() {
        let workload = Workload::new(4);
        let tickets: Vec<_> = (0..4)
            .map(|_| workload.try_reserve().unwrap().unwrap())
            .collect();
        workload.publish_batch(&tickets[..2]);
        assert_eq!(workload.try_take(), Some(tickets[0]));
        assert_eq!(workload.try_take(), Some(tickets[1]));
        workload.stop();
        workload.publish_batch(&tickets[2..]);
        workload.deleted_batch(2);
        workload.publish_batch(&[]);
        workload.deleted_batch(0);
        assert_eq!(workload.try_reserve().unwrap(), None);
        assert_eq!(workload.try_take(), None);
        let snapshot = workload.snapshot();
        assert_eq!(snapshot.written, 4);
        assert_eq!(snapshot.deleted, 2);
        assert_eq!(snapshot.outstanding, 2);
        assert_eq!(snapshot.queued, 2);
    }

    #[test]
    fn stop_tolerates_a_poisoned_mutex() {
        let workload = Arc::new(Workload::new(1));
        let worker = {
            let workload = workload.clone();
            thread::spawn(move || {
                let _guard = workload.state.lock().unwrap();
                panic!("simulate a failed worker");
            })
        };
        assert!(worker.join().is_err());
        workload.stop();
        assert!(workload.state.lock().unwrap_err().into_inner().stopped);
    }
}
