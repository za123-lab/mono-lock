# 仅为本机已有的课程演示 CA 换发网关 HTTPS 叶证书。不会修改系统信任或防火墙。
param([Parameter(Mandatory)][ipaddress]$Address)
$ErrorActionPreference = 'Stop'
$ip = $Address.IPAddressToString
if ($ip -notmatch '^(10\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[01])\.)' -or
    !(Get-NetIPAddress -AddressFamily IPv4 -IPAddress $ip -ErrorAction SilentlyContinue)) {
    throw '请选择本机当前已分配的私网 IPv4'
}
$root = Join-Path $env:LOCALAPPDATA 'MonoClassroom\app63'
$ca = Join-Path $root 'res\raw\mono_ca.pem'
$ssl = Join-Path $env:ProgramFiles 'Git\usr\bin\openssl.exe'
if (!(Test-Path -LiteralPath $ssl)) { $ssl = (Get-Command openssl.exe).Source }
foreach ($file in @($ca,"$root\ca.key","$root\gateway.csr","$root\gateway.key")) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw '缺少本机台架 CA 或原有网关材料，不能自动换发' }
}
$name = Join-Path $root ("gateway-" + $ip + "-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
@"
subjectAltName=IP:$ip
extendedKeyUsage=serverAuth
basicConstraints=critical,CA:FALSE
"@ | Set-Content -LiteralPath "$name.ext" -Encoding ascii
& $ssl x509 -req -days 90 -in "$root\gateway.csr" -CA $ca -CAkey "$root\ca.key" -CAserial "$root\mono_ca.srl" -CAcreateserial -out "$name.pem" -extfile "$name.ext"
if ($LASTEXITCODE) { throw '换发失败，保留原配置' }
& $ssl verify -CAfile $ca -verify_ip $ip -purpose sslserver "$name.pem"
if ($LASTEXITCODE) { throw '校验失败，请勿使用新证书' }
Write-Output "在网关设置中选择 $name.pem 和原来的 gateway.key。旧证书未改动。"
