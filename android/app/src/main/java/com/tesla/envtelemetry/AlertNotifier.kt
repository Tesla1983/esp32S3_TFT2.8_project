package com.tesla.envtelemetry

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build

/**
 * M3 系统通知封装（主源码集，可引用 Android API）。
 *
 * 职责边界：**业务判断（何时通知/冷却/状态机）全部在 ThresholdEngine 纯 JVM 层**；
 * 本类只负责通知渠道创建、权限检查与通知展示/清除。
 *
 * 集成说明（详见 android/docs-integration/M3_INTEGRATION.md）：
 * - `MainActivity.onCreate` 调用 [ensureChannel]（幂等，重复创建无副作用）；
 * - Manifest 已声明 `POST_NOTIFICATIONS`（commit 3ca476a）；Android 13+ 首次进入主页时经
 *   `ActivityResultContracts.RequestPermission` 请求运行时授权；本类**不主动弹窗**，
 *   调用方用 [canNotify]（三条件：运行时权限 / 应用总开关 / 渠道开关）决定是否调用
 *   [notifyHigh]/[notifyLow]；任一条件不满足时仅消费横幅动作（仅应用内横幅）；
 * - 横幅展示由 TelemetryScreen 根据 ThresholdEngine 的 `isBannerActive` 状态渲染。
 */
class AlertNotifier(private val context: Context) {

    /** 创建 `temp_alert` 高优先级通知渠道（minSdk 26，渠道 API 恒可用）。 */
    fun ensureChannel() {
        val manager =
            context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val channel = NotificationChannel(
            CHANNEL_ID,
            "温度阈值提醒",
            NotificationManager.IMPORTANCE_HIGH,
        ).apply {
            description = "温度越过高温/低温阈值时的提醒（含当前温度与阈值）"
            enableVibration(true)
        }
        manager.createNotificationChannel(channel)
    }

    /**
     * 是否允许发系统通知（三条件全部满足才返回 true，任一不满足返回 false，界面据此只显横幅）：
     * ① Android 13+（API 33+）运行时权限 `POST_NOTIFICATIONS` 已授权
     *    （Manifest 声明已完成，commit 3ca476a；运行时请求由集成层负责）；
     * ② `NotificationManager.areNotificationsEnabled()` 为 true（应用级通知总开关，所有版本都查）；
     * ③ 渠道 `temp_alert` 存在且 `importance != IMPORTANCE_NONE`（用户未关闭该渠道）。
     */
    fun canNotify(): Boolean {
        val manager =
            context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        // ② 应用总开关（所有版本）
        if (!manager.areNotificationsEnabled()) return false
        // ① Android 13+ 运行时权限
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            context.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            return false
        }
        // ③ 渠道存在且未被用户关闭（importance == NONE 表示渠道被禁用）
        val channel = manager.getNotificationChannel(CHANNEL_ID) ?: return false
        return channel.importance != NotificationManager.IMPORTANCE_NONE
    }

    /** 高温越界通知：内容含当前温度与高温阈值。 */
    fun notifyHigh(currentC: Double, thresholdC: Double) {
        post(
            id = NOTIFICATION_ID_HIGH,
            title = "高温提醒",
            text = "当前温度 %.1f ℃ 已超过高温阈值 %.1f ℃".format(currentC, thresholdC),
        )
    }

    /** 低温越界通知：内容含当前温度与低温阈值。 */
    fun notifyLow(currentC: Double, thresholdC: Double) {
        post(
            id = NOTIFICATION_ID_LOW,
            title = "低温提醒",
            text = "当前温度 %.1f ℃ 已低于低温阈值 %.1f ℃".format(currentC, thresholdC),
        )
    }

    /** 清除高/低温两条通知（回差解除、横幅 DISMISS 时由调用方触发）。 */
    fun dismissAll() {
        val manager =
            context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        manager.cancel(NOTIFICATION_ID_HIGH)
        manager.cancel(NOTIFICATION_ID_LOW)
    }

    private fun post(id: Int, title: String, text: String) {
        if (!canNotify()) return // 拒绝权限：静默跳过，调用方仍显示横幅
        val manager =
            context.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val notification = Notification.Builder(context, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_dialog_alert) // 用系统图标，避免新增 res 依赖
            .setContentTitle(title)
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .setCategory(Notification.CATEGORY_ALARM)
            .setPriority(Notification.PRIORITY_HIGH)
            .setAutoCancel(true)
            .build()
        manager.notify(id, notification)
    }

    companion object {
        const val CHANNEL_ID = "temp_alert"
        const val NOTIFICATION_ID_HIGH = 2001
        const val NOTIFICATION_ID_LOW = 2002
    }
}
