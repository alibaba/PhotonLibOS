# Discard, write zeroes and write same

How the block transports serve the three commands that clear or release a
range, and what each becomes on the backend `IFile`. Everything a transport
does with them ends in one of two `IFile` operations, so the behaviour of a
device is the behaviour of its backend for those two.

## The mapping

| Command form | `IFile` operation | When the backend cannot | Durability before the completion |
|---|---|---|---|
| discard, without `FEATURE_DISCARD_AS_ZEROES` negotiated | `trim()` | the request still succeeds: a discard is a hint, and a device that keeps the data honours it | none: a discard lands no data |
| discard, with `FEATURE_DISCARD_AS_ZEROES` negotiated | `trim()` | `zero_fill()`: the negotiated bit is the promise that a completed discard reads back as zeros, so a backend that cannot punch a hole has the range cleared | none when `trim()` served it; `fdatasync()` under write-through when the range was cleared, as for any zeroing |
| write zeroes, write same over a zero block, with the UNMAP flag | `trim()`, only while `FEATURE_DISCARD_AS_ZEROES` is in force; otherwise `zero_range()` | `zero_range()` through `zero_fill()` | `fdatasync()` when the initiator asked for FUA or the device is in write-through mode, whether `trim()` or the zeros served it: a punch hole is filesystem metadata the journal has to hold, and before it does a crash hands the old contents back over a range this completion called zeros |
| write zeroes without UNMAP; write same with NDOB or an all-zero data block | `zero_range()` | `zero_fill()` writes zeros with `pwritev()` | `fdatasync()` when the initiator asked for FUA or the device is in write-through mode |
| write same with a data block that is not all zeros, with or without UNMAP | the initiator's iovecs for the block, laid out again and again into one stack array of `IOV_MAX` entries, filled once, and written with `pwritev()`, each call a prefix of the array holding a whole number of blocks; nothing is copied | -- | same as the row above |

The last row is what SBC asks of a device that does not deallocate (WRITE
SAME, Table 237, note e): with UNMAP set and a block that is not zeros, the
block is written, and a punch hole after writing it would destroy the very
data the command carries, so nothing is deallocated. A data-out buffer of
another size than one logical block is `INVALID FIELD IN CDB` before any of
this runs, with UNMAP set as without it.

The two operations are the shortcuts `fs::IFile` defines over `fallocate()`,
which is the one virtual function a backend implements for them:

| `IFile` operation | `fallocate()` mode | Meaning |
|---|---|---|
| `trim(off, len)` | `FALLOC_FL_PUNCH_HOLE \| FALLOC_FL_KEEP_SIZE` | the range reads back as zeros and its space is released |
| `zero_range(off, len)` | `FALLOC_FL_ZERO_RANGE \| FALLOC_FL_KEEP_SIZE` | the range reads back as zeros and keeps its space; on `EINVAL` `IFile` itself falls back to `trim()` and a re-allocation |

`zero_fill(backend, off, len)` (`blk/utils.cpp`) is the transports' own fallback
on top of them: `zero_range()` first, and a zero buffer written with
`pwritev()` where the backend answers `EOPNOTSUPP` or `ENOSYS`.

A discard that `trim()` served is never synced: the kernel attaches no
durability ask to it (`blk_alloc_discard_bio()` allocates `REQ_OP_DISCARD`
with neither `REQ_PREFLUSH` nor `REQ_FUA`), on purpose, whichever cache the
device advertises. SCSI's UNMAP is the same kind of command, and is not synced
either. A write zeroes, or a write same, is a write the initiator asked for,
and is persisted under write-through even when a `trim()` is what served it.

### Why FUA alone does not decide durability

The gate is `fua || write_through`, never `fua` alone:

| Device | What the initiator sends | What the device owes |
|---|---|---|
| advertises a write cache (`FEATURE_FLUSH`, WCE=1) | FUA on the one write it needs durable, or a `SYNCHRONIZE CACHE` after | `fdatasync()` on FUA only; the rest stays cached until the flush |
| advertises none (write-through, WCE=0) | neither: a Linux initiator clears `BLK_FEAT_FUA` together with `BLK_FEAT_WRITE_CACHE`, and the block layer strips what it would have set | `fdatasync()` on every write, as its completion is the only promise made |

virtio-blk, ublk and nbd have no FUA flag for write zeroes (ublk has one,
`UBLK_IO_F_FUA`, set only when the device advertised FUA); for them
write-through alone decides. SBC gives WRITE SAME no FUA bit at all, so for
tcmu's write same write-through alone decides too.

## Per transport

| Transport | discard | write zeroes | write same |
|---|---|---|---|
| ublk | `UBLK_IO_OP_DISCARD` → `trim()`; `EOPNOTSUPP`/`ENOSYS` succeed | `UBLK_IO_OP_WRITE_ZEROES` → `zero_fill()` | unreachable: the ublk driver advertises no write-same capability to the block layer, so `UBLK_IO_OP_WRITE_SAME` is never issued |
| tcmu | UNMAP → `trim()`; where the backend cannot trim the range is zeroed under `FEATURE_DISCARD_AS_ZEROES` (LBPRZ advertised, so reads after an unmap must return zeros), and kept as the hint SBC allows without it | no separate command: the initiator's write zeroes is a WRITE SAME | WRITE SAME(10/16): a zero block, or NDOB, with UNMAP → `trim()`, falling back to `zero_range()`; NDOB or an all-zero block without UNMAP → `zero_range()`; a data block that is not all zeros → the block repeated with `pwritev()`, with or without UNMAP; a data-out buffer of another size than a logical block is `INVALID FIELD IN CDB` |
| nbd | `NBD_CMD_TRIM` → `trim()`; under `FEATURE_DISCARD_AS_ZEROES` a backend that cannot trim has the range cleared, as the protocol's trim alone promises nothing about the contents | `NBD_CMD_WRITE_ZEROES` → `zero_fill()` | none: the protocol has no such command |
| vduse, vhost-user | `VIRTIO_BLK_T_DISCARD` → `trim()`; under `FEATURE_DISCARD_AS_ZEROES` a backend that cannot trim has the range cleared; the range is a 16-byte readable payload after the header (sector, sector count, flags) | `VIRTIO_BLK_T_WRITE_ZEROES` → `trim()` with the UNMAP flag, `zero_fill()` without; the flag is honoured only where `write_zeroes_may_unmap` is published | none: virtio-blk has no such command |

Every transport refuses a read-only device for all three, and a range that
passes the end of the device. On virtio the engine additionally refuses, before
anything reaches the backend: a discard whose flags are not zero and a write
zeroes whose flags carry a bit other than UNMAP, with `VIRTIO_BLK_S_UNSUPP`
(virtio 1.2 §5.2.6); a request of either type whose feature the frontend did
not negotiate, with `VIRTIO_BLK_S_UNSUPP`, since the engine is told the settled
bits and not the offer; a range past the published `max_discard_sectors` or
`max_write_zeroes_sectors`, with `VIRTIO_BLK_S_IOERR`; and a chain that offers
no writable byte for the status, with nothing done.

### What each protocol needs to be told before it may send them

| Transport | discard | write zeroes | write same |
|---|---|---|---|
| ublk | `UBLK_PARAM_TYPE_DISCARD`: `max_discard_sectors` (2^22 sectors, or less where the commit result could not encode the byte count), granularity one block, one segment | same structure: `max_write_zeroes_sectors` | -- |
| tcmu | VPD 0xB0: `MAX_UNMAP_LBA_COUNT` blocks per descriptor, `MAX_UNMAP_DESC_COUNT` descriptors; VPD 0xB2 (thresholds) when discard is offered, its LBPRZ bit (byte 5, 0x04) when `FEATURE_DISCARD_AS_ZEROES` is; UNMAP opcode in the supported-commands page | READ CAPACITY(16) byte 14: LBPME when `FEATURE_DISCARD` is advertised, LBPRZ (0x40) when `FEATURE_DISCARD_AS_ZEROES` is | VPD 0xB0: `MAX_WRITE_SAME_BLOCKS`, WSNZ=1 (a zero count is invalid); WRITE SAME(10/16) in the supported-commands page |
| nbd | transmission flag `NBD_TRANS_SEND_TRIM` | `NBD_TRANS_SEND_WRITE_ZEROES` | -- |
| vduse, vhost-user | `VIRTIO_BLK_F_DISCARD` (bit 13), `max_discard_sectors` = 2^22, `max_discard_seg` = 1, `discard_sector_alignment` = 1 | `VIRTIO_BLK_F_WRITE_ZEROES` (bit 14), `max_write_zeroes_sectors` = 2^22, `max_write_zeroes_seg` = 1, `write_zeroes_may_unmap` = 1 when `FEATURE_DISCARD_AS_ZEROES` is requested and 0 otherwise | -- |

The config fields are read by the driver only while the matching feature is
offered, and stay 0 without it. The two limits are enforced: a virtio request
naming more sectors than the published limit is refused.

### `offered`, `negotiated` and the platform

`BlkDevInfo::offered` names what a transport can serve at all, whatever was
asked for. All transports offer `FEATURE_WRITE_ZEROES`; `FEATURE_DISCARD` is
offered only where `IFile::trim()` has an `fallocate` punch-hole behind it,
which is Linux: zeroing has a portable spelling (`zero_fill()`'s writes) and
discarding does not. `FEATURE_DISCARD_AS_ZEROES` is offered wherever
`FEATURE_DISCARD` is -- except on ublk, whose kernel parameters carry
discard and write zeroes limits back but no read-zero promise, so
`params_features()` could not reconstruct the bit and `validate_params()`
would refuse every reattachment of a config that asked for it. It is
requested separately, and asking for it without `FEATURE_DISCARD` is
`EINVAL` on every transport, tcmu's own `validate()` included. nbd refuses a
config asking for an unoffered bit with `EINVAL`, as its transmission flags
are settled as a whole; the other transports accept the request and the bit
stays visible in `features & ~offered`, not offered to the guest.

`FEATURE_DISCARD_AS_ZEROES` in `negotiated` means the same thing on every
transport that reports it: a completed discard over a range leaves the range
reading as zeros whatever the backend can do. Each transport keeps that
promise the same way -- `trim()` where the backend can punch a hole, the range
cleared where it cannot -- and each publishes it in whatever the protocol
offers: tcmu's LBPRZ in READ CAPACITY(16) and in VPD 0xB2, virtio-blk's
`write_zeroes_may_unmap`, which also lets a write zeroes with the UNMAP flag
be answered by `trim()`. nbd settles the bit together with
`NBD_TRANS_SEND_TRIM`, as its client cannot decline a flag; virtio settles it
when the frontend accepts `VIRTIO_BLK_F_DISCARD`; tcmu and ublk have no
negotiation to settle, and tcmu reports what it was asked for. Without the bit
in `negotiated` a discard is a hint and a backend that cannot trim keeps the
data.

### tcmu and the Linux initiator's zeroing

A tcmu device with `FEATURE_DISCARD_AS_ZEROES` advertises LBPRZ, and the
Linux `sd` driver reads it: with `lbprz` and a WRITE SAME(16) with UNMAP in VPD 0xB0 it
sets `zeroing_mode` to `writesame_16_unmap` (`sd_config_write_same()`), and
from then on routes the block layer's `REQ_OP_WRITE_ZEROES` -- `BLKZEROOUT`,
`fallocate(ZERO_RANGE)`, extent splits -- to WRITE SAME(16) with UNMAP rather
than to writing zeros. The request arrives here as the UNMAP row above, is
served by `trim()` where the backend can and zeroed where it cannot, and the
promise holds either way.

The host can change that at runtime through
`/sys/class/scsi_disk/<sdp>/zeroing_mode` (`writesame_16_unmap`, `writesame`,
`write`) and `/sys/class/scsi_disk/<sdp>/provisioning_mode`; a device that is
re-created starts with the default again.

## Backends

An `IFile` that implements none of this answers `ENOSYS` to `trim()` and
`zero_range()`: discard succeeds as a hint, or clears the range where
`FEATURE_DISCARD_AS_ZEROES` was negotiated; write zeroes and write same write
the zeros, and write same with UNMAP over a zero block is served as a zeroing.
A backend that implements `fallocate()` for the two modes serves every form
without a write. A log-structured writable layer is the case to have in mind:
there both modes can become a zero-filled mapping in the index, so neither
form puts data into the layer.
