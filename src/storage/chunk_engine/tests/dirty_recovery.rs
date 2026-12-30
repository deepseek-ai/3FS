mod common;

use chunk_engine::*;

#[derive(Clone, Copy)]
enum PendingWrite {
    Create,
    InlineToDisk,
    DiskToInline,
    CopyOnWrite,
    Append,
}

fn check_pending_data_recovery(case: PendingWrite) {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: 2,
        use_direct_io_for_wal: true,
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let id = b"p:dirty";
    let old_data = vec![
        0x11;
        if matches!(case, PendingWrite::Append) {
            31
        } else {
            4096
        }
    ];
    let old = if matches!(case, PendingWrite::Create) {
        None
    } else {
        Some(
            engine
                .update(
                    id,
                    &mut UpdateReq {
                        data: old_data.as_ptr() as _,
                        length: old_data.len() as _,
                        without_checksum: true,
                        inline_chunk: matches!(case, PendingWrite::InlineToDisk),
                        ..Default::default()
                    },
                )
                .unwrap(),
        )
    };

    let new_data = vec![0x22; 4096];
    let offset = if matches!(case, PendingWrite::Append) {
        old_data.len() as u32
    } else {
        0
    };
    let pending = engine
        .update_chunk(
            id,
            &mut UpdateReq {
                data: new_data.as_ptr() as _,
                length: new_data.len() as _,
                offset,
                without_checksum: true,
                inline_chunk: matches!(case, PendingWrite::DiskToInline),
                is_put: !matches!(case, PendingWrite::Append),
                ..Default::default()
            },
        )
        .unwrap();
    if matches!(case, PendingWrite::Append) {
        assert_eq!(old.as_ref().unwrap().meta().pos, pending.meta().pos);
    } else if matches!(case, PendingWrite::CopyOnWrite) {
        assert_ne!(old.as_ref().unwrap().meta().pos, pending.meta().pos);
    }
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    assert_eq!(engine.count_dirty_chunks().unwrap(), 1);

    // Corrupt the pending bytes, including the appended tail when both
    // versions share a position. For disk -> inline, the committed disk
    // version must still be checked before its dirty marker can be cleared.
    let corrupt_committed = matches!(case, PendingWrite::DiskToInline);
    if corrupt_committed {
        old.as_ref().unwrap().pwrite(&[0xff], 0, true).unwrap();
    } else {
        pending.chunk.pwrite(&[0xff], offset, true).unwrap();
    }
    drop(pending);
    drop(old);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    // Shared-position recovery must verify both lengths even with the normal
    // startup setting: recovering the old prefix can mark the same block as
    // written before the appended bytes have been checked.
    let force_verify = !matches!(case, PendingWrite::Append);
    let result = engine.check_dirty_chunks_on_load(force_verify);
    if common::fiemap_unsupported(&result) {
        return;
    }
    let err = result.unwrap_err();
    assert!(matches!(err, Error::ChecksumMismatch(_)), "{err:?}");
    // A failed startup check must keep the marker so a later attempt cannot
    // silently accept and commit the corrupt pending write.
    assert_eq!(engine.count_dirty_chunks().unwrap(), 1);
    assert_eq!(engine.query_uncommitted_chunks(b"p:").unwrap().len(), 1);

    if corrupt_committed {
        engine
            .get(id)
            .unwrap()
            .unwrap()
            .pwrite(&old_data, 0, true)
            .unwrap();
    } else {
        let list = engine.writing_list.get(b"p:".as_slice()).unwrap();
        list.get(id.as_slice())
            .unwrap()
            .chunk
            .pwrite(&new_data, offset, true)
            .unwrap();
    }
    engine.check_dirty_chunks_on_load(force_verify).unwrap();
    assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
    engine.handle_uncommitted_chunks(b"p:", 1).unwrap();
    let chunk = engine.get(id).unwrap().unwrap();
    let expected = if matches!(case, PendingWrite::Append) {
        [old_data, new_data].concat()
    } else {
        new_data
    };
    if chunk.is_inline() {
        assert_eq!(
            chunk.meta().inline_data.as_ref().unwrap().as_slice(),
            expected
        );
    } else {
        let mut data = vec![0; expected.len()];
        chunk.pread(&mut data, 0, true).unwrap();
        assert_eq!(data, expected);
    }
    assert_eq!(chunk.meta().checksum, crc_fast::crc32_iscsi(&expected));
}

#[test]
fn dirty_recovery_checks_pending_inline_to_disk() {
    check_pending_data_recovery(PendingWrite::InlineToDisk);
}

#[test]
fn dirty_recovery_checks_pending_creation() {
    check_pending_data_recovery(PendingWrite::Create);
}

#[test]
fn dirty_recovery_checks_pending_copy_on_write() {
    check_pending_data_recovery(PendingWrite::CopyOnWrite);
}

#[test]
fn dirty_recovery_checks_pending_append_at_shared_position() {
    check_pending_data_recovery(PendingWrite::Append);
}

#[test]
fn dirty_recovery_checks_committed_disk_with_pending_inline() {
    check_pending_data_recovery(PendingWrite::DiskToInline);
}
