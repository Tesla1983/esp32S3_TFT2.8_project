/* 受控 trap 捕获/返回：替换 rt.ll 的两个 trap 记录函数。
 *
 * wasm 运行时把 trap 记录在 __blood_last_trap、置 __blood_wasm_latch=2 后
 * llvm.trap()（Xtensa ill.n → ESP panic 重启）。这里在 C 侧接管：
 *   - 若调用方经 blood_bridge_call() 武装了 setjmp，则记录 kind 后 longjmp 回 C；
 *   - 否则退回 __builtin_trap()，保持原「不可恢复」panic 语义。
 * 限制：longjmp 跳过中间 Blood 栈帧（不展开 drop）；只允许同一任务内恢复，
 * 禁止跨任务/跨中断 longjmp。恢复后 latch 复位为 0。
 */
#include "blood_bridge.h"
#include <setjmp.h>
#include <string.h>

typedef struct {
    int32_t kind;
    int32_t expr_id;
    uint32_t site;
    int32_t len;
} blood_trap_rec_t;

extern volatile int32_t __blood_wasm_latch;
extern blood_trap_rec_t __blood_last_trap;

static jmp_buf s_jb;
static volatile int s_armed;   /* 1 = 已武装 setjmp，等待 trap 恢复 */
static volatile int s_kind;
static volatile int s_expr_id;
static blood_alloc_stats_t s_trap_alloc_snap; /* longjmp 前的活动分配快照 */

static void __attribute__((noreturn))
trap_finish(int32_t kind, int32_t fn_id, int32_t expr_id)
{
    __blood_last_trap.kind = kind;
    __blood_last_trap.expr_id = expr_id;
    __blood_last_trap.site = (uint32_t)fn_id;
    __blood_last_trap.len = 0;
    __blood_wasm_latch = 2;
    blood_bridge_alloc_counters(&s_trap_alloc_snap); /* longjmp 前取证 */
    if (s_armed) {
        s_armed = 0;
        s_kind = (int)kind;
        s_expr_id = (int)expr_id;
        longjmp(s_jb, 1);
    }
    __builtin_trap();
}

void __blood_wasm_record_trap_id(int32_t kind, int32_t fn_id, int32_t expr_id)
{
    trap_finish(kind, fn_id, expr_id);
}

void __blood_wasm_record_trap(int32_t kind, const void *site)
{
    (void)site;
    trap_finish(kind, 0, -1);
}

void blood_bridge_last_trap_alloc_snapshot(blood_alloc_stats_t *out)
{
    if (out) *out = s_trap_alloc_snap;
}

int blood_bridge_call(blood_bridge_fn_t fn, void *arg, blood_bridge_trap_info_t *info)
{
    blood_bridge_trap_info_t ti;
    memset(&ti, 0, sizeof(ti));
    if (!fn) {
        ti.trapped = -1;
        if (info) *info = ti;
        return 0;
    }
    if (s_armed) {
        /* 单执行上下文约束被破坏（嵌套/并发进入）：拒绝而不是踩坏 setjmp 上下文 */
        ti.trapped = -1;
        if (info) *info = ti;
        return 0;
    }
    s_kind = 0;
    s_expr_id = -1;
    s_armed = 1;
    int rc;
    if (setjmp(s_jb) == 0) {
        rc = fn(arg);
        s_armed = 0;
    } else {
        s_armed = 0;
        ti.trapped = 1;
        ti.trap_kind = s_kind;
        ti.trap_expr = s_expr_id;
        rc = 0;
        __blood_wasm_latch = 0; /* 恢复单上下文空闲态 */
    }
    if (info) *info = ti;
    return rc;
}
