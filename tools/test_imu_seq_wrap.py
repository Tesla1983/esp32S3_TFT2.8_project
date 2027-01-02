#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""IMU 无锁环形缓冲：uint32 序号回绕与同核抢占窗口模型校验（2027-01-02 审计）。

模型严格对应 components/imu_source/imu_source.c::ring_publish() 与
imu_source_get_latest() 的发布/选取语义（64 槽位、uint32 序号、release/acquire
可见性抽象）：
  写者：s->seq = published+1 → s_ring[write_idx] = *s →
        write_idx = (write_idx+1)%64 → published++ → s_write_seq = published
  读者：seq = s_write_seq；若 0 ⇒ 无数据；idx = (seq-1)%64；
        校验 s_write_seq 未变且 s_ring[idx].seq == seq，否则重试（≤4）。

🔴 边界说明：本脚本校验的是算法模型（含回绕与抢占注入），不是实板 C 二进制回归；
   uint32 回绕到 0 的该拍被当作「尚无数据」跳过一次，下一拍恢复（M8-1.4.1 封存记录）。

用法：python tools/test_imu_seq_wrap.py [--selftest]
退出码：0 = 全部通过；1 = 失败。
"""
from __future__ import annotations

import argparse
import sys

MASK32 = 0xFFFFFFFF
RING = 64
MAX_RETRY = 4


class RingModel:
    def __init__(self, published: int = 0) -> None:
        published &= MASK32
        self.published = published
        self.write_idx = published % RING
        self.write_seq = published  # 已提交的发布序号
        self.ring: list[dict] = [{"seq": 0, "payload": None} for _ in range(RING)]
        self.seq_errors = 0
        self.hook = None  # 抢占注入点：在写槽位后、提交 s_write_seq 前触发

    def publish(self, payload) -> int:
        next_seq = (self.published + 1) & MASK32
        self.ring[self.write_idx] = {"seq": next_seq, "payload": payload}
        self.write_idx = (self.write_idx + 1) % RING
        self.published = (self.published + 1) & MASK32
        if self.hook:
            self.hook()
        self.write_seq = self.published  # release store
        return next_seq

    def get_latest(self):
        for _ in range(MAX_RETRY):
            seq_snap = self.write_seq  # acquire load
            if seq_snap == 0:
                return None  # ESP_ERR_INVALID_STATE: 还没有任何数据
            idx = (seq_snap - 1) % RING
            tmp = self.ring[idx]
            if self.write_seq != seq_snap:
                self.seq_errors += 1
                continue
            if tmp["seq"] != seq_snap:
                self.seq_errors += 1
                continue
            return tmp
        return None


def check(cond: bool, label: str, errors: list[str]) -> None:
    if not cond:
        errors.append(label)


def selftest() -> int:
    errs: list[str] = []

    # 1) 普通连续发布：每次读取都返回最新已提交帧
    r = RingModel()
    for i in range(1, 1001):
        assert r.publish(f"p{i}") == i
        got = r.get_latest()
        check(got is not None and got["seq"] == i and got["payload"] == f"p{i}",
              f"normal seq={i}", errs)
    check(r.seq_errors == 0, "normal seq_errors", errs)

    # 2) uint32 回绕邻域（0xFFFFFFF0 → 0 → 1）：槽位映射与序号自洽
    r = RingModel(0xFFFFFFF0)
    for k in range(1, 40):
        seq = r.publish(f"w{k}")
        got = r.get_latest()
        if seq == 0:
            # 回绕到 0 的该拍：s_write_seq=0 ⇒ 读者视为「尚无数据」，下一拍恢复
            check(got is None, "wrap-to-zero skipped frame", errs)
        else:
            check(got is not None and got["seq"] == seq and got["payload"] == f"w{k}",
                  f"wrap seq={seq}", errs)
    check(r.seq_errors == 0, "wrap seq_errors", errs)
    check(r.published == 0xFFFFFFF0 + 39 - 0x100000000, "wrap published counter", errs)

    # 3) 槽位不变量：写入前 write_idx 恒等于 (next_seq-1)%64（含回绕）
    r = RingModel(0xFFFFFFC0)
    inv_ok = True
    for _ in range(200):
        idx_before = r.write_idx
        next_seq = (r.published + 1) & MASK32
        if idx_before != (next_seq - 1) % RING:
            inv_ok = False
        r.publish(idx_before)
    check(inv_ok, "slot invariant (seq-1)%64 across wrap", errs)

    # 4) 同核抢占注入：写者已写新槽位但尚未 store s_write_seq 时读者抢占
    #    ⇒ 必须返回上一已提交样本，而不是未提交的新帧（无撕裂）
    r = RingModel()
    r.publish("committed")
    seen = []

    def preempt_reader() -> None:
        seen.append(r.get_latest())

    r.hook = preempt_reader
    r.publish("uncommitted")
    r.hook = None
    check(len(seen) == 1 and seen[0] is not None and
          seen[0]["seq"] == 1 and seen[0]["payload"] == "committed",
          "preempt sees only committed frame", errs)
    got = r.get_latest()
    check(got is not None and got["seq"] == 2 and got["payload"] == "uncommitted",
          "after commit sees new frame", errs)
    check(r.seq_errors == 0, "preempt seq_errors", errs)

    if errs:
        for e in errs[:20]:
            print(f"IMU_SEQ_WRAP_FAIL: {e}", file=sys.stderr)
        return 1
    print("IMU_SEQ_WRAP_SELFTEST: PASS (normal/wrap/slot-invariant/preempt)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--selftest", action="store_true", required=True)
    ap.parse_args()
    return selftest()


if __name__ == "__main__":
    sys.exit(main())
