package com.tesla.envtelemetry

/** 结构化端点：仅 http/80，主机仅 .local 或私有 IPv4，路径固定 /api/sensor。 */
data class Endpoint(val scheme: String, val host: String, val port: Int) {
    val apiUrl: String get() = "$scheme://$host:$port/api/sensor"

    companion object {
        const val DEFAULT_HOST = "esp32s3-env-5bf8.local"
        private const val DEFAULT_PORT = 80
        private val LABEL = Regex("^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$")

        fun parse(input: String): Endpoint? {
            val text = input.trim()
            if (text.isEmpty()) return null
            if (text.any { it.isWhitespace() || it.code < 0x20 || it.code == 0x7f }) return null
            if (text.any { it == '/' || it == '?' || it == '#' || it == '@' || it == '\\' }) return null
            val authority = when {
                text.startsWith("http://") -> text.removePrefix("http://")
                text.contains("://") -> return null
                else -> text
            }
            if (authority.isEmpty()) return null
            val host: String
            val port: Int
            when (authority.count { it == ':' }) {
                0 -> {
                    host = authority
                    port = DEFAULT_PORT
                }
                1 -> {
                    val idx = authority.indexOf(':')
                    host = authority.substring(0, idx)
                    val portText = authority.substring(idx + 1)
                    if (portText.isEmpty() || portText.any { !it.isDigit() }) return null
                    port = portText.toIntOrNull() ?: return null
                }
                else -> return null
            }
            if (port != DEFAULT_PORT) return null
            if (!isValidHost(host)) return null
            return Endpoint("http", host, port)
        }

        fun isValidHost(host: String): Boolean {
            if (host.isEmpty() || host.length > 253) return false
            if (host.endsWith(".local")) {
                val base = host.removeSuffix(".local")
                if (base.isEmpty()) return false
                return base.split('.').all { it.length in 1..63 && LABEL.matches(it) }
            }
            return isPrivateIpv4(host)
        }

        private fun isPrivateIpv4(host: String): Boolean {
            val parts = host.split('.')
            if (parts.size != 4) return false
            val octets = IntArray(4)
            for (i in 0..3) {
                val p = parts[i]
                if (p.isEmpty() || p.length > 3 || p.any { !it.isDigit() }) return false
                if (p.length > 1 && p[0] == '0') return false
                octets[i] = p.toIntOrNull() ?: return false
                if (octets[i] !in 0..255) return false
            }
            val a = octets[0]
            val b = octets[1]
            return a == 10 ||
                (a == 172 && b in 16..31) ||
                (a == 192 && b == 168) ||
                (a == 169 && b == 254)
        }
    }
}
