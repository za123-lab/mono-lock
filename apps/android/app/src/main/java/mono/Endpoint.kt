package cn.edu.hbua.mono

object Endpoint {
    private val form = Regex("""https://([0-9]{1,3}(?:\.[0-9]{1,3}){3}):([1-9][0-9]{0,4})/?""")
    fun parse(raw: String): String? {
        val parts = form.matchEntire(raw.trim()) ?: return null
        val (ip, port) = parts.destructured
        val octets = ip.split('.').map {
            if (it.length > 1 && it[0] == '0') return null
            it.toInt().also { value -> if (value > 255) return null }
        }
        val (a,b) = octets
        val local = a == 10 || a == 172 && b in 16..31 || a == 192 && b == 168
        // The gateway requires an explicit port in the exact Origin.
        if (!local || port.toInt() !in 1..65535 || port == "443") return null
        return "https://$ip:$port/"
    }
}
