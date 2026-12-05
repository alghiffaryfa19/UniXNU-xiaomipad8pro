// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// The one line `sysctl -n machdep.piano_data_io` prints (NativeRamBlock::directStatsSysctl), as a format string, so a host test
// (Test/dataio.cpp) formats it exactly as the kernel does.
//
// CONTRACT: `store_state=N` is the LAST field of the line. Userland parses it as a whole space-delimited field and older
// consumers (piano-data-concurrent before 2026-11-29, host bench and qualification scripts) match `store_state=N$`. New
// counters go BEFORE it, never after: a field appended after store_state silently disabled the boot-time concurrent switch on
// 2026-11-29 (combined10). The buffer must also hold the whole line: a truncated line loses the last field first.
#define PIANO_DATA_IO_LINE_MAX 3800
#define PIANO_DATA_IO_FORMAT \
  "mode=%s depth=%u inflight_max=%u waits=%llu bitmap_publications=%llu write_back=%u dirty=%u fua=%llu cached=%llu " \
  "fua_ticks=%llu cached_ticks=%llu flushes=%llu barriers=%llu forced=%llu queue=%u readers=%d writers=%d " \
  "pending=%u accepted=%llu full=%llu finished=%llu callbacks=%llu queue_ticks=%llu worker_ticks=%llu " \
  "callback_ticks=%llu ufs_slots=%u ufs_peak=%u ufs_waits=%llu batch=%u batch_pending=%llu batches=%llu " \
  "batch_blocks=%llu batch_pages=%llu batch_limit=%llu split=%u split_reqs=%llu split_cmds=%llu admits=%llu " \
  "depth_sum=%llu pipe=%u pipe_max=%u pipe_issued=%llu pipe_reaped=%llu pipe_pending=%u pipe_peak=%u pipe_fail=%llu " \
  "rd_sz=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu wr_sz=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu store_rd_ticks=%llu " \
  "store_sync_ticks=%llu ram=%u qual=%u scratch=%u persist=%u state=%u lba=%llu pages=%llu bound=%llu " \
  "generation=%llu flags=%u seed=%08x store_seed=%08x errors=%llu reset_after=%u reset_fastboot=%u " \
  "store_rd=%llu/%lluus store_wr=%llu/%lluus store_sync=%llu/%lluus store_max=%lluus stages=%u open=%u " \
  "depth_poll=%u depth_live=%u small_reserve=%u small_waits=%llu reserved_takes=%llu open_changes=%llu ufs_irq=%d " \
  "split_sets=%u/%u split_peak=%u async_large=%u/%u large_handed=%llu large_inline=%llu large_queue_us=%llu " \
  "large_peak=%u large_publishes=%llu zero_copy=%u zero_copy_cmds=%llu " \
  "volatile_pages=%llu resident_mib=%llu held_mib=%llu peak_mib=%llu budget_mib=%llu unmapped_pages=%llu " \
  "refused_space=%llu refused_memory=%llu volatile_waits=%llu chunk_failures=%llu ready_mib=%llu reserve_mib=%llu " \
  "fallback_chunks=%llu exhausted_rounds=%llu store_state=%u"
#define PIANO_DATA_IO_LAST_FIELD "store_state="
