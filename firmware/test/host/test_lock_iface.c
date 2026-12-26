/*
 * test_lock_iface.c — 公共接口聚合头 lock_iface.h 的「接口兼容性探针」。
 *
 * 若 02/03/04/05 四个业务头都在 include 路径中：验证它们与本头聚合后无重复定义/签名冲突，
 * 并调用不同名适配函数（错误归一、字符方法码→数值枚举）。
 * 若业务头未就位（例如在无业务头的干净工作树）：打印 SKIP 并返回 0。
 *
 * 本文件不实现任何业务替身、不链接业务 .c；真实四模块联合编译由 tools/run-lock-joint.sh 完成。
 */
#include <stdio.h>
#include "lock_iface.h"

int main(void)
{
#if defined(LOCK_IFACE_HAVE_ACCESS) && defined(LOCK_IFACE_HAVE_PIN_POLICY) && \
    defined(LOCK_IFACE_HAVE_ALERT) && defined(LOCK_IFACE_HAVE_EVENT)
    /* 类型完整性/共存检查（sizeof 迫使编译器看到完整类型，避免栈上实例化大结构）。 */
    unsigned long a_sz  = (unsigned long)sizeof(lock_access_t);
    unsigned long p_sz  = (unsigned long)sizeof(lock_pin_policy_t);
    unsigned long al_sz = (unsigned long)sizeof(lock_alert_t);
    unsigned long e_sz  = (unsigned long)sizeof(lock_event_window_t);

    /* 错误基准可归一，字符方法码可映射到 05 数值枚举（仅编译期，不链接业务实现）。 */
    lock_iface_status_t st = lock_iface_status_norm((int)LOCK_ACCESS_ERR_STORE);
    uint8_t mf = lock_iface_event_method_from_char('F');

    printf("test_lock_iface: OK access=%lu pin=%lu alert=%lu event=%lu norm(STORE)=%d method(F)=%u\n",
           a_sz, p_sz, al_sz, e_sz, (int)st, (unsigned)mf);
    return (st == LOCK_IFACE_ERR_IO && mf == LOCK_EVENT_METHOD_FP) ? 0 : 1;
#else
    printf("test_lock_iface: SKIP (02/03/04/05 业务头未全部就位)\n");
    return 0;
#endif
}
