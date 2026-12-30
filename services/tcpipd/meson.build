net_packet_object = custom_target(
  'silt-net-packet-object',
  input: 'net_packet.c',
  output: 'silt_net_packet.o',
  depfile: 'silt_net_packet.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

tcpipd_sources = [
  'net_ring',
  'link_arp',
  'ipv4',
  'ipv6',
  'udp_dhcp',
  'tcp',
  'ipc',
  'rendezvous',
  'main',
]
tcpipd_objects = [net_packet_object]
foreach src : tcpipd_sources
  tcpipd_objects += [
    custom_target(
      'silt-service-tcpipd-' + src + '-object',
      input: src + '.c',
      output: 'silt_service_tcpipd_' + src + '.o',
      depfile: 'silt_service_tcpipd_' + src + '.o.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-I' + source_root / 'services/tcpipd',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

tcpipd_app = custom_target(
  'silt-service-tcpipd-app',
  input: tcpipd_objects,
  output: 'tcpipd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'tcpipd': tcpipd_app}

silt_net_packet_test = executable(
  'silt_net_packet_test',
  files('test_net_packet.c', 'net_packet.c'),
  native: true,
  c_args: service_host_c_args,
  install: false,
)
test('net-packet', silt_net_packet_test, suite: ['silt', 'services'])
