#!/usr/bin/ucode
// 把 uhttpd 的 DER 证书/私钥转成 nginx 需要的 PEM。
// OpenWrt 的 px5g 生成的是 DER，nginx 只认 PEM，这里在启动前做一次转换。
'use strict';

let fs = require('fs');

const TBL = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';

function b64(s) {
	let n = length(s), out = '', line = '';
	for (let i = 0; i < n; i += 3) {
		let a = ord(s, i);
		let b = (i + 1 < n) ? ord(s, i + 1) : 0;
		let c = (i + 2 < n) ? ord(s, i + 2) : 0;
		let v = (a << 16) | (b << 8) | c;
		line += substr(TBL, (v >> 18) & 63, 1) + substr(TBL, (v >> 12) & 63, 1)
			+ ((i + 1 < n) ? substr(TBL, (v >> 6) & 63, 1) : '=')
			+ ((i + 2 < n) ? substr(TBL, v & 63, 1) : '=');
		if (length(line) >= 64) {
			out += line + '\n';
			line = '';
		}
	}
	if (length(line))
		out += line + '\n';
	return out;
}

function convert(src, dst, label) {
	let der = fs.readfile(src);
	if (!der || !length(der))
		return false;
	let body = substr(der, 0, 1) == '-' ? der : b64(der);
	if (length(body) && substr(body, -1) != '\n')
		body += '\n';
	fs.writefile(dst, '-----BEGIN ' + label + '-----\n' + body + '-----END ' + label + '-----\n');
	return true;
}

let ok = convert('/etc/uhttpd.crt', '/etc/nginx/mmdvm.crt', 'CERTIFICATE');
ok = convert('/etc/uhttpd.key', '/etc/nginx/mmdvm.key', 'EC PRIVATE KEY') && ok;
exit(ok ? 0 : 1);
