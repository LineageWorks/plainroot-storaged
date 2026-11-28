project(
  'plainroot-storaged', 'cpp',
  version: '0.1.0',
  license: 'LGPL-3.0-or-later',
  license_files: ['LICENSE', 'COPYING'],
  meson_version: '>= 1.3.0',
  default_options: [
    'warning_level=3',
    'cpp_std=c++23',
    'default_library=shared',
  ],
)

systemd_dep = dependency('libsystemd', method: 'pkg-config')
storage_dep = dependency('plainroot-storage', method: 'pkg-config')

storaged = executable(
  'plainroot-storaged',
  ['src/main.cpp', 'src/storage_service.cpp', 'src/storage_operations.cpp',
   'src/mount_policy.cpp'],
  include_directories: include_directories('src'),
  dependencies: [systemd_dep, storage_dep],
  install: true,
)

networkd = executable(
  'plainroot-networkd',
  ['src/network_main.cpp', 'src/network_service.cpp',
   'src/sftp_mount_policy.cpp', 'src/sftp_mountpoint.cpp',
   'src/fuse_capability.cpp'],
  include_directories: include_directories('src'),
  dependencies: [systemd_dep],
  install: true,
)

network_service_tests = executable(
  'plainroot-network-service-dbus-tests',
  ['tests/network_service_dbus_test.cpp', 'src/network_service.cpp',
   'src/sftp_mount_policy.cpp', 'src/sftp_mountpoint.cpp',
   'src/fuse_capability.cpp'],
  include_directories: include_directories('src'),
  dependencies: [systemd_dep, storage_dep],
  cpp_args: ['-DPLAINROOT_NETWORK_TESTING'],
  build_by_default: get_option('build_tests'),
)
test(
  'Network service D-Bus and fake user-systemd lifecycle',
  find_program('bash'),
  args: [files('tests/run_network_dbus_test.sh'),
         network_service_tests],
  timeout: 30,
)

install_data(
  'data/org.plainroot.Storaged.service',
  install_dir: get_option('datadir') / 'dbus-1/system-services',
)
install_data(
  'data/org.plainroot.Storaged.conf',
  install_dir: get_option('datadir') / 'dbus-1/system.d',
)
install_data(
  'data/org.plainroot.storaged.policy',
  install_dir: get_option('datadir') / 'polkit-1/actions',
)
install_data(
  'data/plainroot-storaged.service',
  install_dir: get_option('prefix') / 'lib/systemd/system',
)
install_data(
  'data/plainroot-fuse.conf',
  install_dir: get_option('prefix') / 'lib/tmpfiles.d',
)
tmpfiles_program = find_program('systemd-tmpfiles', required: false)
if tmpfiles_program.found()
  test(
    'FUSE tmpfiles rule syntax',
    tmpfiles_program,
    args: ['--create', '--boot', '--dry-run',
           files('data/plainroot-fuse.conf')],
  )
endif
networkd_service_config = configuration_data()
networkd_service_config.set(
  'BINDIR', join_paths(get_option('prefix'), get_option('bindir')),
)
networkd_dbus_service = configure_file(
  input: 'data/org.plainroot.Networkd.service.in',
  output: 'org.plainroot.Networkd.service',
  configuration: networkd_service_config,
)
networkd_user_service = configure_file(
  input: 'data/plainroot-networkd.service.in',
  output: 'plainroot-networkd.service',
  configuration: networkd_service_config,
)
install_data(networkd_dbus_service,
  install_dir: get_option('datadir') / 'dbus-1/services')
install_data(networkd_user_service,
  install_dir: get_option('prefix') / 'lib/systemd/user')

networkd_activation_tests = executable(
  'plainroot-networkd-activation-tests',
  'tests/network_activation_test.cpp',
  dependencies: systemd_dep,
  build_by_default: get_option('build_tests'),
)
test(
  'Networkd Exec D-Bus activation on a private bus',
  find_program('bash'),
  args: [files('tests/run_network_activation_test.sh'),
         networkd, networkd_dbus_service, networkd_user_service,
         networkd_activation_tests],
  timeout: 20,
)

test_runner = find_program('bash')
test(
  'Storaged session-bus snapshot bridge',
  test_runner,
  args: [files('tests/run_dbus_snapshot_test.sh'), storaged,
         'session'],
  timeout: 20,
)
test(
  'Storaged system-bus connection path on private bus',
  test_runner,
  args: [files('tests/run_dbus_snapshot_test.sh'), storaged,
         'system-address'],
  timeout: 20,
)
test(
  'Storaged D-Bus activation through private bus',
  test_runner,
  args: [files('tests/run_dbus_activation_test.sh'), storaged],
  timeout: 20,
)
test(
  'Storaged root-only refresh policy on private bus',
  test_runner,
  args: [files('tests/run_dbus_policy_test.sh'), storaged,
         files('data/org.plainroot.Storaged.conf')],
  timeout: 20,
)

mount_policy_tests = executable(
  'plainroot-storaged-mount-policy-tests',
  ['tests/mount_policy_test.cpp', 'src/mount_policy.cpp'],
  include_directories: include_directories('src'),
  dependencies: storage_dep,
  build_by_default: get_option('build_tests'),
)
test('Storaged local mount policy', mount_policy_tests)

sftp_mount_policy_tests = executable(
  'plainroot-storaged-sftp-mount-policy-tests',
  ['tests/sftp_mount_policy_test.cpp', 'src/sftp_mount_policy.cpp'],
  include_directories: include_directories('src'),
  build_by_default: get_option('build_tests'),
)
test('Storaged SFTP mount policy', sftp_mount_policy_tests)

sftp_mountpoint_tests = executable(
  'plainroot-storaged-sftp-mountpoint-tests',
  ['tests/sftp_mountpoint_test.cpp', 'src/sftp_mountpoint.cpp'],
  include_directories: include_directories('src'),
  build_by_default: get_option('build_tests'),
)
test('Storaged SFTP mountpoint ownership', sftp_mountpoint_tests)

fuse_capability_tests = executable(
  'plainroot-storaged-fuse-capability-tests',
  ['tests/fuse_capability_test.cpp', 'src/fuse_capability.cpp'],
  include_directories: include_directories('src'),
  build_by_default: get_option('build_tests'),
)
test('Storaged FUSE mount capability policy', fuse_capability_tests)

operation_state_tests = executable(
  'plainroot-storaged-operation-state-tests',
  'tests/operation_state_test.cpp',
  include_directories: include_directories('src'),
  build_by_default: get_option('build_tests'),
)
test('Storaged operation state transitions', operation_state_tests)

operation_dbus_tests = executable(
  'plainroot-storaged-operation-dbus-tests',
  'tests/operation_dbus_test.cpp',
  include_directories: include_directories('src'),
  dependencies: systemd_dep,
  build_by_default: get_option('build_tests'),
)
test(
  'Storaged operation authorization on a private bus',
  test_runner,
  args: [files('tests/run_operation_dbus_test.sh'),
         operation_dbus_tests, storaged],
  timeout: 20,
)

operation_integration_service = executable(
  'plainroot-storaged-operation-test-service',
  ['src/main.cpp', 'src/storage_service.cpp', 'src/storage_operations.cpp',
   'src/mount_policy.cpp', 'tests/fake_storage_catalog.cpp'],
  include_directories: include_directories('src'),
  dependencies: [systemd_dep,
                 storage_dep.partial_dependency(compile_args: true,
                                                includes: true)],
  build_by_default: get_option('build_tests'),
)
operation_integration_tests = executable(
  'plainroot-storaged-operation-integration-tests',
  'tests/operation_integration_test.cpp',
  include_directories: include_directories('src'),
  dependencies: systemd_dep,
  build_by_default: get_option('build_tests'),
)
test(
  'Storaged mount lifecycle on private D-Bus and mount namespace',
  test_runner,
  args: [files('tests/run_operation_integration_test.sh'),
         operation_integration_tests,
         operation_integration_service],
  timeout: 60,
)
