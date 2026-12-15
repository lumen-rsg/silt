#!/usr/bin/env python3
"""Offline NevFS image expander (preserves all existing inodes, data, and GDT)."""

import os
import struct
import sys

NEVFS_MAGIC = 0x4E564653
NEVFS_JOURNAL_MAGIC = 0x314A564E
NEVFS_VERSION = 1
NEVFS_BLOCK_SIZE = 4096
NEVFS_BLOCKS_PER_GROUP = 8192
NEVFS_INODES_PER_GROUP = 2048
NEVFS_INODE_SIZE = 128
NEVFS_MAX_GROUPS = 64


def resize_nevfs(img_path: str, target_mb: int) -> None:
    if target_mb <= 0:
        raise ValueError(f"target size must be positive: {target_mb}")

    actual_size = os.path.getsize(img_path)
    new_bytes = target_mb * 1024 * 1024
    new_blocks = new_bytes // NEVFS_BLOCK_SIZE

    with open(img_path, "r+b") as f:
        f.seek(NEVFS_BLOCK_SIZE)
        sb = bytearray(f.read(NEVFS_BLOCK_SIZE))
        if len(sb) != NEVFS_BLOCK_SIZE:
            raise ValueError("image truncated before superblock")

        (
            magic,
            version,
            block_size,
            old_blocks,
            old_inodes,
            old_free_blocks,
            old_free_inodes,
            first_data_block,
            blocks_per_group,
            inodes_per_group,
            inode_size,
        ) = struct.unpack_from("<11I", sb, 0)

        if magic != NEVFS_MAGIC or version != NEVFS_VERSION:
            raise ValueError(f"invalid NevFS superblock magic={magic:#x} version={version}")
        if (
            block_size != NEVFS_BLOCK_SIZE
            or blocks_per_group != NEVFS_BLOCKS_PER_GROUP
            or inodes_per_group != NEVFS_INODES_PER_GROUP
            or inode_size != NEVFS_INODE_SIZE
        ):
            raise ValueError("unsupported NevFS geometry")
        if actual_size < old_blocks * block_size:
            raise ValueError("image file smaller than superblock blocks_count")
        if new_blocks == old_blocks:
            print(f"{img_path}: already {old_blocks} blocks ({target_mb} MiB)")
            return
        if new_blocks < old_blocks:
            raise ValueError(f"shrinking NevFS is unsupported ({old_blocks} -> {new_blocks} blocks)")

        journal_start = 44 if first_data_block >= 64 else 8
        f.seek(journal_start * block_size)
        jhdr = f.read(block_size)
        if any(jhdr):
            jmagic = struct.unpack_from("<I", jhdr, 0)[0]
            if jmagic == NEVFS_JOURNAL_MAGIC:
                raise ValueError("NevFS image has an unreplayed committed journal; sync/mount cleanly first")

        old_usable = old_blocks - first_data_block
        new_usable = new_blocks - first_data_block
        old_num_groups = (old_usable + blocks_per_group - 1) // blocks_per_group
        new_num_groups = (new_usable + blocks_per_group - 1) // blocks_per_group

        if old_num_groups == 0 or new_num_groups > NEVFS_MAX_GROUPS:
            raise ValueError(f"group count out of range: {old_num_groups} -> {new_num_groups} (max {NEVFS_MAX_GROUPS})")
        if old_inodes != old_num_groups * inodes_per_group:
            raise ValueError("superblock inodes_count mismatch")

        meta_blocks = 2 + (inodes_per_group * inode_size + block_size - 1) // block_size
        # Check tail group fits data blocks
        tail_start = first_data_block + (new_num_groups - 1) * blocks_per_group
        if new_blocks - tail_start <= meta_blocks:
            raise ValueError("target size leaves tail group smaller than its metadata")

        gdt_offset = 2 * block_size
        f.seek(gdt_offset)
        gdt = bytearray(f.read(block_size))

        sum_fb = 0
        sum_fi = 0
        for g in range(old_num_groups):
            off = g * 32
            bb, ib, it, fb, fi, ud = struct.unpack_from("<IIIHHH", gdt, off)
            expected_start = first_data_block + g * blocks_per_group
            if bb != expected_start or ib != expected_start + 1 or it != expected_start + 2:
                raise ValueError(f"GDT group {g} corrupted: ({bb}, {ib}, {it})")
            sum_fb += fb
            sum_fi += fi
        if sum_fb != old_free_blocks or sum_fi != old_free_inodes:
            raise ValueError(
                f"superblock/GDT free mismatch: fb {sum_fb}!={old_free_blocks} or fi {sum_fi}!={old_free_inodes}"
            )

        # Extend backing file (zero-fills new groups' inode bitmaps and inode tables)
        f.truncate(new_bytes)

        added_blocks = 0
        added_inodes = 0

        # If previous last group was partial, unmask newly exposed data blocks
        last_g = old_num_groups - 1
        last_start = first_data_block + last_g * blocks_per_group
        old_big = min(blocks_per_group, old_blocks - last_start)
        new_big = min(blocks_per_group, new_blocks - last_start)
        if new_big > old_big:
            off = last_g * 32
            bb, ib, it, fb, fi, ud = struct.unpack_from("<IIIHHH", gdt, off)
            f.seek(bb * block_size)
            bm = bytearray(f.read(block_size))
            for bit in range(old_big, new_big):
                bm[bit // 8] &= ~(1 << (bit % 8))
            f.seek(bb * block_size)
            f.write(bm)
            tail_added = new_big - old_big
            struct.pack_into("<H", gdt, off + 12, fb + tail_added)
            added_blocks += tail_added

        # Initialize new groups
        meta_bitmap = bytearray(block_size)
        for bit in range(meta_blocks):
            meta_bitmap[bit // 8] |= 1 << (bit % 8)

        for g in range(old_num_groups, new_num_groups):
            g_start = first_data_block + g * blocks_per_group
            big = min(blocks_per_group, new_blocks - g_start)
            data_blocks = big - meta_blocks
            bb = g_start
            ib = g_start + 1
            it = g_start + 2

            f.seek(bb * block_size)
            f.write(meta_bitmap)
            struct.pack_into("<IIIHHH14x", gdt, g * 32, bb, ib, it, data_blocks, inodes_per_group, 0)
            added_blocks += data_blocks
            added_inodes += inodes_per_group

        struct.pack_into("<II", sb, 12, new_blocks, new_num_groups * inodes_per_group)
        struct.pack_into("<II", sb, 20, old_free_blocks + added_blocks, old_free_inodes + added_inodes)

        f.seek(NEVFS_BLOCK_SIZE)
        f.write(sb)
        f.seek(gdt_offset)
        f.write(gdt)
        f.flush()
        os.fsync(f.fileno())

        print(
            f"Resized {img_path}: {old_blocks} -> {new_blocks} blocks ({target_mb} MiB), "
            f"groups {old_num_groups} -> {new_num_groups}, "
            f"free_blocks {old_free_blocks} -> {old_free_blocks + added_blocks}"
        )


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <image.img> <target_size_mb>", file=sys.stderr)
        return 1
    resize_nevfs(sys.argv[1], int(sys.argv[2]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
