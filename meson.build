project('prime-scanout', 'c',
  version: '0.1.0',
  license: 'MIT',
  default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'])

cc = meson.get_compiler('c')

vulkan = dependency('vulkan')
wayland_client = dependency('wayland-client')
wayland_protocols = dependency('wayland-protocols')
wayland_scanner = find_program(dependency('wayland-scanner', native: true)
  .get_variable(pkgconfig: 'wayland_scanner'))
gbm = dependency('gbm')
libdrm = dependency('libdrm')
threads = dependency('threads')

protocols_dir = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir')
protocol_sources = []
foreach p : [
  ['linux-dmabuf-v1', 'stable/linux-dmabuf/linux-dmabuf-v1.xml'],
  ['color-management-v1', 'staging/color-management/color-management-v1.xml'],
  ['tearing-control-v1', 'staging/tearing-control/tearing-control-v1.xml'],
]
  xml = protocols_dir / p[1]
  protocol_sources += custom_target(p[0] + '-client-protocol.h',
    input: xml, output: p[0] + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  protocol_sources += custom_target(p[0] + '-protocol.c',
    input: xml, output: p[0] + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach

layer = shared_library('VkLayer_prime_scanout',
  'src/layer.c', 'src/swapchain.c', protocol_sources,
  dependencies: [vulkan, wayland_client, gbm, libdrm, threads],
  c_args: ['-Wno-unused-parameter', '-Wno-missing-field-initializers'],
  gnu_symbol_visibility: 'hidden',
  install: true)

manifest = configuration_data()
# A bare name, found on the library path (also inside Steam's container)
manifest.set('library_path', 'libVkLayer_prime_scanout.so')
configure_file(input: 'layer/VkLayer_prime_scanout.json.in',
  output: 'VkLayer_prime_scanout.json',
  configuration: manifest,
  install_dir: get_option('datadir') / 'vulkan' / 'explicit_layer.d')

# For running from the build tree: VK_ADD_LAYER_PATH=<builddir>/dev
dev_manifest = configuration_data()
dev_manifest.set('library_path', meson.current_build_dir() / 'libVkLayer_prime_scanout.so')
configure_file(input: 'layer/VkLayer_prime_scanout.json.in',
  output: 'VkLayer_prime_scanout_dev.json',
  configuration: dev_manifest)
