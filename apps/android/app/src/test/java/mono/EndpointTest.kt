package cn.edu.hbua.mono
import org.junit.Assert.*
import org.junit.Test

class EndpointTest {
    @Test fun privateAddresses() {
        for (host in listOf("10.0.0.1","172.16.0.1","172.31.255.254","192.168.1.1")) {
            val value = "https://$host:8443"
            assertEquals("$value/",Endpoint.parse(value))
            assertEquals("$value/",Endpoint.parse("$value/"))
        }
    }
    @Test fun rejectUnsafeInputs() {
        val valid = "https://192.168.0.1:8443"
        for (value in listOf("http://10.0.0.1:8443","https://127.0.0.1:8443","https://192.168.0.1",
            "https://172.32.1.1:8080","https://172.15.1.1:8080","https://10.0.0.256:80",
            "https://10.0.00.2:8443","https://10.0.0.1:65536","https://10.0.0.1:0",
            "https://10.0.0.1:443","https://u@10.0.0.1:8443","file:///data","javascript:alert(1)",
            "$valid/other","$valid/#login","$valid/?key=x","$valid@other.net/","$valid.evil/"))
            assertNull(value,Endpoint.parse(value))
    }
}
