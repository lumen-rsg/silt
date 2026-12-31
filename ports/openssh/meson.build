openssh_root = source_root / 'vendor/openssh-10.6p2'
if not fs.is_file(openssh_root / 'version.h')
  error(
    'OpenSSH sources are not prepared; run tools/prepare_openssh.py before meson setup',
  )
endif

openssh_includes = include_directories(
  '.',
  '../../vendor/openssh-10.6p2',
  '../../vendor/openssh-10.6p2/openbsd-compat',
  '../../include/silt',
  '../libressl/include',
  '../../vendor/libressl-4.4.1/include',
  '../../vendor/zlib-1.3.1',
)

openssh_c_args = [
  '-march=armv8-a',
  '-mtune=cortex-a72',
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-O2',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-D_GNU_SOURCE',
  '-D_READ_WRITE_RETURN_TYPE=long',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-pointer-sign',
  '-Wno-implicit-fallthrough',
  '-Wno-deprecated-declarations',
  '-Wno-unused-function',
  '-Wno-unused-variable',
  '-Wno-unused-but-set-variable',
  '-Wno-missing-field-initializers',
  '-Wno-cast-function-type',
  '-Wno-format',
  '-Wno-format-extra-args',
  '-Wno-char-subscripts',
  '-Wno-clobbered',
  '-Wno-unterminated-string-initialization',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

openbsd_compat_sources = files(
  '../../vendor/openssh-10.6p2/openbsd-compat/arc4random.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/arc4random_uniform.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/base64.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/basename.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bcrypt_pbkdf.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bindresvport.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/blowfish.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/daemon.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/dirname.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/explicit_bzero.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/fmt_scaled.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/freezero.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/fnmatch.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/getcwd.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/getgrouplist.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/getopt_long.c',
  'getrrsetbyname_stub.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/glob.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/inet_aton.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/inet_ntoa.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/inet_ntop.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/md5.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/memmem.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/mktemp.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/pwcache.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/readpassphrase.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/reallocarray.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/recallocarray.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/rresvport.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/setenv.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/setproctitle.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/sha1.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/sha2.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/sigact.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strcasestr.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strlcat.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strlcpy.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strmode.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strndup.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strnlen.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strptime.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strsep.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strtoll.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strtonum.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strtoull.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/strtoul.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/timingsafe_bcmp.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/vis.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-asprintf.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-closefrom.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-cygwin_util.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-err.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-flock.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-getentropy.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-getline.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-getpagesize.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-getpeereid.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-malloc.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-misc.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-nextstep.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-openpty.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-poll.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-pselect.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-setres_id.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-signal.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-snprintf.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-statvfs.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-timegm.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/bsd-waitpid.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/fake-rfc2553.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/kludge-fd_set.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/openssl-compat.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/libressl-api-compat.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-aix.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-irix.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-linux.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-linux-selinux.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-prngd.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-solaris.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-net.c',
  '../../vendor/openssh-10.6p2/openbsd-compat/port-uw.c',
)

libssh_sources = files(
  '../../vendor/openssh-10.6p2/ssh_api.c',
  '../../vendor/openssh-10.6p2/ssherr.c',
  '../../vendor/openssh-10.6p2/sshbuf.c',
  '../../vendor/openssh-10.6p2/sshkey.c',
  '../../vendor/openssh-10.6p2/sshbuf-getput-basic.c',
  '../../vendor/openssh-10.6p2/sshbuf-misc.c',
  '../../vendor/openssh-10.6p2/sshbuf-getput-crypto.c',
  '../../vendor/openssh-10.6p2/krl.c',
  '../../vendor/openssh-10.6p2/bitmap.c',
  '../../vendor/openssh-10.6p2/authfd.c',
  '../../vendor/openssh-10.6p2/authfile.c',
  '../../vendor/openssh-10.6p2/canohost.c',
  '../../vendor/openssh-10.6p2/channels.c',
  '../../vendor/openssh-10.6p2/cipher.c',
  '../../vendor/openssh-10.6p2/cipher-aes.c',
  '../../vendor/openssh-10.6p2/cipher-aesctr.c',
  '../../vendor/openssh-10.6p2/cleanup.c',
  '../../vendor/openssh-10.6p2/compat.c',
  '../../vendor/openssh-10.6p2/fatal.c',
  '../../vendor/openssh-10.6p2/hostfile.c',
  '../../vendor/openssh-10.6p2/log.c',
  '../../vendor/openssh-10.6p2/match.c',
  '../../vendor/openssh-10.6p2/moduli.c',
  '../../vendor/openssh-10.6p2/nchan.c',
  '../../vendor/openssh-10.6p2/packet.c',
  '../../vendor/openssh-10.6p2/readpass.c',
  '../../vendor/openssh-10.6p2/ttymodes.c',
  '../../vendor/openssh-10.6p2/xmalloc.c',
  '../../vendor/openssh-10.6p2/addr.c',
  '../../vendor/openssh-10.6p2/addrmatch.c',
  '../../vendor/openssh-10.6p2/atomicio.c',
  '../../vendor/openssh-10.6p2/dispatch.c',
  '../../vendor/openssh-10.6p2/mac.c',
  '../../vendor/openssh-10.6p2/misc.c',
  '../../vendor/openssh-10.6p2/utf8.c',
  '../../vendor/openssh-10.6p2/monitor_fdpass.c',
  '../../vendor/openssh-10.6p2/rijndael.c',
  '../../vendor/openssh-10.6p2/ssh-ecdsa.c',
  '../../vendor/openssh-10.6p2/ssh-ecdsa-sk.c',
  '../../vendor/openssh-10.6p2/ssh-ed25519-sk.c',
  '../../vendor/openssh-10.6p2/ssh-rsa.c',
  '../../vendor/openssh-10.6p2/dh.c',
  '../../vendor/openssh-10.6p2/msg.c',
  '../../vendor/openssh-10.6p2/dns.c',
  '../../vendor/openssh-10.6p2/entropy.c',
  '../../vendor/openssh-10.6p2/gss-genr.c',
  '../../vendor/openssh-10.6p2/umac.c',
  '../../vendor/openssh-10.6p2/umac128.c',
  '../../vendor/openssh-10.6p2/smult_curve25519_ref.c',
  '../../vendor/openssh-10.6p2/poly1305.c',
  '../../vendor/openssh-10.6p2/chacha.c',
  '../../vendor/openssh-10.6p2/cipher-chachapoly.c',
  '../../vendor/openssh-10.6p2/cipher-chachapoly-libcrypto.c',
  '../../vendor/openssh-10.6p2/ssh-ed25519.c',
  '../../vendor/openssh-10.6p2/digest-openssl.c',
  '../../vendor/openssh-10.6p2/digest-libc.c',
  '../../vendor/openssh-10.6p2/libcrux-mlkem-mldsa.c',
  '../../vendor/openssh-10.6p2/ssh-mldsa-eddsa.c',
  '../../vendor/openssh-10.6p2/hmac.c',
  '../../vendor/openssh-10.6p2/ed25519.c',
  '../../vendor/openssh-10.6p2/ed25519-openssl.c',
  '../../vendor/openssh-10.6p2/kex.c',
  '../../vendor/openssh-10.6p2/kex-names.c',
  '../../vendor/openssh-10.6p2/kexdh.c',
  '../../vendor/openssh-10.6p2/kexgex.c',
  '../../vendor/openssh-10.6p2/kexecdh.c',
  '../../vendor/openssh-10.6p2/kexc25519.c',
  '../../vendor/openssh-10.6p2/kexgexc.c',
  '../../vendor/openssh-10.6p2/kexgexs.c',
  '../../vendor/openssh-10.6p2/kexmlkem768ecdh.c',
  '../../vendor/openssh-10.6p2/kexsntrup761x25519.c',
  '../../vendor/openssh-10.6p2/kexmlkem768x25519.c',
  '../../vendor/openssh-10.6p2/sntrup761.c',
  '../../vendor/openssh-10.6p2/kexgen.c',
  '../../vendor/openssh-10.6p2/sftp-realpath.c',
  '../../vendor/openssh-10.6p2/platform-pledge.c',
  '../../vendor/openssh-10.6p2/platform-tracing.c',
  '../../vendor/openssh-10.6p2/platform-misc.c',
  '../../vendor/openssh-10.6p2/sshbuf-io.c',
  '../../vendor/openssh-10.6p2/misc-agent.c',
  '../../vendor/openssh-10.6p2/ssherr-libcrypto.c',
  '../../vendor/openssh-10.6p2/ssh-sk-client.c',
)

ssh_keygen_sources = files(
  '../../vendor/openssh-10.6p2/ssh-keygen.c',
  '../../vendor/openssh-10.6p2/sshsig.c',
  '../../vendor/openssh-10.6p2/ssh-pkcs11.c',
)

ssh_client_sources = files(
  '../../vendor/openssh-10.6p2/ssh.c',
  '../../vendor/openssh-10.6p2/readconf.c',
  '../../vendor/openssh-10.6p2/clientloop.c',
  '../../vendor/openssh-10.6p2/sshtty.c',
  '../../vendor/openssh-10.6p2/sshconnect.c',
  '../../vendor/openssh-10.6p2/sshconnect2.c',
  '../../vendor/openssh-10.6p2/mux.c',
  '../../vendor/openssh-10.6p2/ssh-pkcs11.c',
)

silt_openbsd_compat = static_library(
  'silt-openbsd-compat',
  openbsd_compat_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_ssh = static_library(
  'silt-ssh',
  libssh_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_ssh_keygen_lib = static_library(
  'silt-ssh-keygen',
  ssh_keygen_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_ssh_client_lib = static_library(
  'silt-ssh-client',
  ssh_client_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

sshd_sources = files(
  '../../vendor/openssh-10.6p2/sshd.c',
  '../../vendor/openssh-10.6p2/platform-listen.c',
  '../../vendor/openssh-10.6p2/servconf.c',
  '../../vendor/openssh-10.6p2/srclimit.c',
  '../../vendor/openssh-10.6p2/groupaccess.c',
  '../../vendor/openssh-10.6p2/auth2-methods.c',
  '../../vendor/openssh-10.6p2/ssh-pkcs11-client.c',
)

sshd_common_sources = files(
  '../../vendor/openssh-10.6p2/auth-rhosts.c',
  '../../vendor/openssh-10.6p2/auth-passwd.c',
  'auth-passwd-silt.c',
  '../../vendor/openssh-10.6p2/audit.c',
  '../../vendor/openssh-10.6p2/audit-bsm.c',
  '../../vendor/openssh-10.6p2/audit-linux.c',
  '../../vendor/openssh-10.6p2/platform.c',
  '../../vendor/openssh-10.6p2/sshpty.c',
  '../../vendor/openssh-10.6p2/sshlogin.c',
  '../../vendor/openssh-10.6p2/servconf.c',
  '../../vendor/openssh-10.6p2/serverloop.c',
  '../../vendor/openssh-10.6p2/auth.c',
  '../../vendor/openssh-10.6p2/auth2.c',
  '../../vendor/openssh-10.6p2/auth2-methods.c',
  '../../vendor/openssh-10.6p2/auth-options.c',
  '../../vendor/openssh-10.6p2/session.c',
  '../../vendor/openssh-10.6p2/auth2-chall.c',
  '../../vendor/openssh-10.6p2/groupaccess.c',
  '../../vendor/openssh-10.6p2/auth-bsdauth.c',
  '../../vendor/openssh-10.6p2/auth2-hostbased.c',
  '../../vendor/openssh-10.6p2/auth2-kbdint.c',
  '../../vendor/openssh-10.6p2/auth2-none.c',
  '../../vendor/openssh-10.6p2/auth2-passwd.c',
  '../../vendor/openssh-10.6p2/auth2-pubkey.c',
  '../../vendor/openssh-10.6p2/auth2-pubkeyfile.c',
  '../../vendor/openssh-10.6p2/monitor_wrap.c',
  '../../vendor/openssh-10.6p2/auth-krb5.c',
  '../../vendor/openssh-10.6p2/auth2-gss.c',
  '../../vendor/openssh-10.6p2/gss-serv.c',
  '../../vendor/openssh-10.6p2/gss-serv-krb5.c',
  '../../vendor/openssh-10.6p2/loginrec.c',
  '../../vendor/openssh-10.6p2/auth-pam.c',
  '../../vendor/openssh-10.6p2/auth-shadow.c',
  '../../vendor/openssh-10.6p2/auth-sia.c',
  '../../vendor/openssh-10.6p2/sftp-server.c',
  '../../vendor/openssh-10.6p2/sftp-common.c',
  '../../vendor/openssh-10.6p2/uidswap.c',
  '../../vendor/openssh-10.6p2/ssh-pkcs11-client.c',
)

sshd_session_sources = files(
  '../../vendor/openssh-10.6p2/sshd-session.c',
  '../../vendor/openssh-10.6p2/monitor.c',
  '../../vendor/openssh-10.6p2/platform-listen.c',
)

sshd_auth_sources = files(
  '../../vendor/openssh-10.6p2/sshd-auth.c',
  '../../vendor/openssh-10.6p2/sandbox-null.c',
)

silt_sshd_lib = static_library(
  'silt-sshd',
  sshd_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_sshd_common_lib = static_library(
  'silt-sshd-common',
  sshd_common_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_sshd_session_lib = static_library(
  'silt-sshd-session',
  sshd_session_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_sshd_auth_lib = static_library(
  'silt-sshd-auth',
  sshd_auth_sources,
  include_directories: openssh_includes,
  c_args: openssh_c_args,
  dependencies: musl_headers_dep,
  install: false,
)

silt_ssh_so = custom_target(
  'silt-ssh-so',
  output: 'libssh.so.1',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libssh.so.1',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_ssh,
    silt_openbsd_compat,
    '-Wl,--no-whole-archive',
    silt_crypto_so,
    silt_zlib_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_ssh, silt_openbsd_compat, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
  build_by_default: true,
)
silt_lib_targets += {'libssh.so.1': silt_ssh_so}
silt_lib_names += ['libssh.so.1']

openssh_pie_args = silt_dyn_pie_link_args + [
  '-Wl,--export-dynamic',
  '-Wl,-u,pkcs11_key_free',
  '-Wl,-u,pkcs11_sign',
]

ssh_keygen_app = custom_target(
  'silt-ssh-keygen-app',
  output: 'ssh-keygen.elf',
  command: [cross_cc] + openssh_pie_args + [
    '-Wl,--start-group', silt_musl_crt_objs, silt_ssh_keygen_lib, '-Wl,--end-group',
    silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_ssh_keygen_lib, silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
)
test('ssh-keygen-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_ssh_so,
    '--lib', silt_crypto_so,
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    ssh_keygen_app,
  ])
silt_app_targets += {'ssh-keygen': ssh_keygen_app}
silt_app_names += ['ssh-keygen']

ssh_app = custom_target(
  'silt-ssh-app',
  output: 'ssh.elf',
  command: [cross_cc] + openssh_pie_args + [
    '-Wl,--start-group', silt_musl_crt_objs, silt_ssh_client_lib, '-Wl,--end-group',
    silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_ssh_client_lib, silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
)
test('ssh-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_ssh_so,
    '--lib', silt_crypto_so,
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    ssh_app,
  ])
silt_app_targets += {'ssh': ssh_app}
silt_app_names += ['ssh']

sshd_app = custom_target(
  'silt-sshd-app',
  output: 'sshd.elf',
  command: [cross_cc] + openssh_pie_args + [
    '-Wl,--start-group', silt_musl_crt_objs, silt_sshd_lib, silt_sshd_common_lib, '-Wl,--end-group',
    silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_sshd_lib, silt_sshd_common_lib, silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
)
test('sshd-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_ssh_so,
    '--lib', silt_crypto_so,
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    sshd_app,
  ])
silt_app_targets += {'sshd': sshd_app}
silt_app_names += ['sshd']

sshd_session_app = custom_target(
  'silt-sshd-session-app',
  output: 'sshd-session.elf',
  command: [cross_cc] + openssh_pie_args + [
    '-Wl,--start-group', silt_musl_crt_objs, silt_sshd_session_lib, silt_sshd_common_lib, '-Wl,--end-group',
    silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_sshd_session_lib, silt_sshd_common_lib, silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
)
test('sshd-session-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_ssh_so,
    '--lib', silt_crypto_so,
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    sshd_session_app,
  ])
silt_app_targets += {'sshd-session': sshd_session_app}
silt_app_names += ['sshd-session']

sshd_auth_app = custom_target(
  'silt-sshd-auth-app',
  output: 'sshd-auth.elf',
  command: [cross_cc] + openssh_pie_args + [
    '-Wl,--start-group', silt_musl_crt_objs, silt_sshd_auth_lib, silt_sshd_common_lib, '-Wl,--end-group',
    silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_sshd_auth_lib, silt_sshd_common_lib, silt_ssh_so, silt_crypto_so, silt_zlib_so, silt_musl_so, ld_silt_so],
)
test('sshd-auth-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_ssh_so,
    '--lib', silt_crypto_so,
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    sshd_auth_app,
  ])
silt_app_targets += {'sshd-auth': sshd_auth_app}
silt_app_names += ['sshd-auth']
