package com.tesla.envtelemetry

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.Looper

/**
 * M4 设备发现结果候选（仅供设置页展示与确认，不直接作为请求目标）。
 *
 * - [trustedHost]：来自 NsdServiceInfo.hostName，仅当以 `.local` 结尾且通过
 *   [Endpoint.isValidHost] 校验才非空；这是唯一允许回填的主机名来源。
 * - [candidateHost]：由实例名按 `esp32s3-env-[0-9a-f]{4}` 推导的候选主机名
 *   （仍需过 [Endpoint.isValidHost] 校验；回填功能必须在 ≥2 台不同真机验证
 *   `.local` 可被系统 DNS/OkHttp 解析后才允许启用，见方案 §6.1）。
 * - [displayIps]：解析出的 IP，仅供人工排障展示；绝不回填 Endpoint、
 *   不写入默认地址池（回退路径为手输 NSC 白名单 IP）。
 */
data class DiscoveredDevice(
    val serviceName: String,
    val trustedHost: String?,
    val candidateHost: String?,
    val displayIps: List<String>,
)

/**
 * M4 设备发现：`NsdManager` 扫描 `_http._tcp.`，只做“查找/确认在线与展示”。
 *
 * 边界（对应方案 §6.1，不可反向改变）：
 * - 当前固件 mDNS TXT `host=` 未落地，本类不依赖、不读取 TXT；
 * - `serviceName` 是服务实例名（如 "ESP32-S3 Env Telemetry"），不是主机名，绝不当主机名；
 * - 绝不回填解析 IP；发现列表仅展示，回退路径为手输 NSC 白名单 IP；
 * - `MulticastLock` best-effort：获取失败不阻塞发现；try/finally 保证释放；
 *   发现超时（默认 5 s）自动停止并释放锁；
 * - 集成方需在 Manifest 声明 `CHANGE_WIFI_MULTICAST_STATE`（见 M4_INTEGRATION.md）。
 *
 * 用法（设置页）：
 * ```
 * val discovery = NsdDiscovery(applicationContext)
 * discovery.start { devices ->
 *     // 列表展示；点击仅回填 trustedHost/candidateHost（规则见 DiscoveredDevice 注释）
 * }
 * // 5 s 后自动停止；也可提前调用 discovery.stop()
 * ```
 */
class NsdDiscovery(
    private val appContext: Context,
    private val timeoutMs: Long = DEFAULT_TIMEOUT_MS,
) {
    private val mutex = Any()
    private val handler = Handler(Looper.getMainLooper())

    private var nsdManager: NsdManager? = null
    private var discoveryListener: NsdManager.DiscoveryListener? = null
    private var multicastLock: WifiManager.MulticastLock? = null
    private var discovering = false
    private var stopped = false
    private var delivered = false
    private val devices = LinkedHashMap<String, DiscoveredDevice>()
    private var onResult: ((List<DiscoveredDevice>) -> Unit)? = null

    /** 启动发现；结果在 5 s 超时或手动 [stop] 后一次性回调（始终投递到主线程）。
     *
     * 线程约定：start/stop 应在主线程调用（stop 允许任意线程兜底调用，回调仍会
     * 切回主线程）；NSD 生命周期（discover/resolve/stop 回调）当前按“一次发现
     * 会话内串行、结果一次性交付”的弱串行化假设设计，深度并发改造留待 M4
     * 集成阶段（见 M4_INTEGRATION.md §3）。
     */
    fun start(callback: (List<DiscoveredDevice>) -> Unit) {
        synchronized(mutex) {
            if (discovering) return
            devices.clear()
            delivered = false
            stopped = false
            onResult = callback
            discovering = true
        }
        acquireMulticastLockBestEffort()
        val manager = appContext.getSystemService(Context.NSD_SERVICE) as? NsdManager
        if (manager == null) {
            stop()
            return
        }
        nsdManager = manager
        val listener = object : NsdManager.DiscoveryListener {
            override fun onDiscoveryStarted(regType: String) {}

            override fun onServiceFound(serviceInfo: NsdServiceInfo) {
                if (!isHttpTcpService(serviceInfo)) return
                val name = serviceInfo.serviceName ?: return
                synchronized(mutex) {
                    if (stopped) return
                    if (!devices.containsKey(name)) {
                        devices[name] = DiscoveredDevice(
                            serviceName = name,
                            trustedHost = null,
                            candidateHost = candidateHostName(name),
                            displayIps = emptyList(),
                        )
                    }
                }
                resolveBestEffort(manager, serviceInfo)
            }

            override fun onServiceLost(serviceInfo: NsdServiceInfo) {
                val name = serviceInfo.serviceName ?: return
                synchronized(mutex) { devices.remove(name) }
            }

            override fun onDiscoveryStopped(serviceType: String) {}

            override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {
                stop()
            }

            override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {
                // 停止失败也按已停处理，避免阻塞 5 s 超时口径的结果返回
                finishStopped()
            }
        }
        discoveryListener = listener
        try {
            manager.discoverServices(SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, listener)
        } catch (e: Exception) {
            stop()
            return
        }
        handler.postDelayed({ stop() }, timeoutMs)
    }

    /** 手动停止（可在任意线程调用）；释放组播锁并一次性在主线程交付结果。 */
    fun stop() {
        val manager: NsdManager?
        val listener: NsdManager.DiscoveryListener?
        synchronized(mutex) {
            if (!discovering || stopped) return
            stopped = true
            manager = nsdManager
            listener = discoveryListener
        }
        try {
            if (manager != null && listener != null) {
                manager.stopServiceDiscovery(listener)
            }
        } catch (e: Exception) {
            // best-effort：停止失败由 finishStopped 兜底
        } finally {
            releaseMulticastLock()
            finishStopped()
        }
    }

    private fun finishStopped() {
        handler.removeCallbacksAndMessages(null)
        val snapshot: List<DiscoveredDevice>
        val callback: ((List<DiscoveredDevice>) -> Unit)?
        synchronized(mutex) {
            if (delivered) return
            delivered = true
            discovering = false
            snapshot = devices.values.toList()
            callback = onResult
            onResult = null
        }
        // 回调统一投递到主线程：stop() 允许在后台线程调用（如调用方超时兜底），
        // handler 即主线程 Looper Handler，保证结果回调始终在主线程执行，
        // 与 start() KDoc 的主线程回调承诺一致。
        handler.post { callback?.invoke(snapshot) }
    }

    private fun resolveBestEffort(manager: NsdManager, serviceInfo: NsdServiceInfo) {
        try {
            manager.resolveService(serviceInfo, object : NsdManager.ResolveListener {
                override fun onResolveFailed(info: NsdServiceInfo, errorCode: Int) {
                    // best-effort：解析失败仅影响展示信息，不影响发现结果
                }

                override fun onServiceResolved(info: NsdServiceInfo) {
                    val name = info.serviceName ?: return
                    // 方案 §6.1：经 InetAddress 取主机名（Android 常返回 IP 字面量，
                    // 由 trustedHostName 的 .local + Endpoint 校验自然过滤），不依赖 API 34+ 的
                    // NsdServiceInfo.hostName。
                    val trusted = trustedHostName(info.host?.hostName)
                    val ips = displayIpsOf(info)
                    synchronized(mutex) {
                        if (stopped) return
                        val prev = devices[name]
                        if (prev != null) {
                            devices[name] = prev.copy(
                                trustedHost = trusted ?: prev.trustedHost,
                                displayIps = ips,
                            )
                        }
                    }
                }
            })
        } catch (e: Exception) {
            // best-effort：解析入口异常不阻塞发现
        }
    }

    private fun isHttpTcpService(info: NsdServiceInfo): Boolean {
        val type = info.serviceType ?: return false
        return type.startsWith(SERVICE_TYPE_PREFIX)
    }

    private fun displayIpsOf(info: NsdServiceInfo): List<String> {
        return try {
            val addr = info.host ?: return emptyList()
            val ip = addr.hostAddress ?: return emptyList()
            listOf(ip)
        } catch (e: Exception) {
            emptyList()
        }
    }

    private fun acquireMulticastLockBestEffort() {
        try {
            val wifi = appContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                ?: return
            val lock = wifi.createMulticastLock(MULTICAST_LOCK_TAG)
            lock.setReferenceCounted(false)
            lock.acquire()
            synchronized(mutex) { multicastLock = lock }
        } catch (e: Exception) {
            // best-effort：组播锁获取失败不阻塞发现（多数系统 NsdManager 无需组播锁）
        }
    }

    private fun releaseMulticastLock() {
        val held: WifiManager.MulticastLock?
        synchronized(mutex) {
            held = multicastLock
            multicastLock = null
        }
        try {
            if (held != null && held.isHeld) {
                held.release()
            }
        } catch (e: Exception) {
            // best-effort：释放失败仅告警，绝不崩溃
        }
    }

    companion object {
        const val SERVICE_TYPE = "_http._tcp."
        const val SERVICE_TYPE_PREFIX = "_http._tcp"
        const val DEFAULT_TIMEOUT_MS = 5_000L
        private const val MULTICAST_LOCK_TAG = "nsd-envtelemetry-m4"
        private val INSTANCE_NAME_PATTERN = Regex("^esp32s3-env-([0-9a-f]{4})$")

        /**
         * 实例名推导候选主机名：实例名匹配 `esp32s3-env-[0-9a-f]{4}` 时可推导
         * `esp32s3-env-xxxx.local`（仍需过 Endpoint 校验）。
         * 注意：回填该候选必须在 ≥2 台不同真机验证系统 DNS/OkHttp 能解析 `.local`
         * 之后才允许启用（方案 §6.1 真机验证门槛）。
         */
        fun candidateHostName(serviceName: String): String? {
            val m = INSTANCE_NAME_PATTERN.matchEntire(serviceName.trim()) ?: return null
            val host = "esp32s3-env-" + m.groupValues[1] + ".local"
            return if (Endpoint.isValidHost(host)) host else null
        }

        /**
         * 可信主机名：仅接受 hostName 以 `.local` 结尾且通过 [Endpoint.isValidHost]
         * 校验的值。Android 上 `NsdServiceInfo.hostName` 可能是 null、IP 字面量或
         * 未验证值，一律不盲信；`serviceName`（实例名）不是主机名，绝不接受。
         */
        fun trustedHostName(hostName: String?): String? {
            if (hostName == null) return null
            val name = hostName.trim()
            if (!name.endsWith(".local")) return null
            return if (Endpoint.isValidHost(name)) name else null
        }
    }
}
