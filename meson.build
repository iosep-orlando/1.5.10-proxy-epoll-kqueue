project('proxy', 'c',
  version: '1.0.0',
  license: 'MIT',
  meson_version: '>= 1.3',
  default_options: [
    'c_std=c11',
    'warning_level=3',   # -Wall -Wextra -Wpedantic
    'werror=true',
    'buildtype=debugoptimized',
  ],
)

cc = meson.get_compiler('c')
system = host_machine.system()

# C11 estricto esconde POSIX/BSD: se piden explícitamente.
if system == 'linux'
  add_project_arguments('-D_GNU_SOURCE', language: 'c')
elif system == 'darwin'
  add_project_arguments('-D_DARWIN_C_SOURCE', language: 'c')
else
  add_project_arguments('-D_DEFAULT_SOURCE', '-D__BSD_VISIBLE=1', language: 'c')
endif
add_project_arguments('-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes', '-Wno-unused-parameter', language: 'c')

threads = dependency('threads')

io_backend = get_option('io_backend')
if io_backend == 'auto'
  io_backend = system == 'linux' ? 'epoll' : 'kqueue'
endif
io_deps = []
if io_backend == 'kqueue' and system == 'linux'
  io_deps += dependency('libkqueue')   # kqueue emulado sobre epoll: sirve para probar io_event_kqueue.c
endif
message('io_event: ' + io_backend)

# tomlc99 tal cual viene: sin las advertencias estrictas del proyecto.
toml_lib = static_library('tomlc99', 'third_party/tomlc99/toml.c',
  override_options: ['warning_level=0', 'werror=false'])
toml_dep = declare_dependency(link_with: toml_lib,
  include_directories: include_directories('third_party/tomlc99', is_system: true))

inc = include_directories('include')

core_src = files(
  'src/io_event_common.c',
  'src/io_event_' + io_backend + '.c',
  'src/buffer_pool.c',
  'src/log.c',
  'src/http_parser.c',
  'src/backend_pool.c',
  'src/router.c',
  'src/config.c',
  'src/shared.c',
  'src/health.c',
  'src/stats.c',
  'src/listener.c',
  'src/connection.c',
  'src/worker.c',
)

core_lib = static_library('proxycore', core_src,
  include_directories: inc,
  dependencies: [threads, io_deps, toml_dep])
core_dep = declare_dependency(link_with: core_lib,
  include_directories: inc,
  dependencies: [threads, io_deps, toml_dep])

proxy_exe = executable('proxy', 'src/main.c', dependencies: core_dep, install: true)

# Backend HTTP mínimo: para la demo, las pruebas de integración y el benchmark.
backend_exe = executable('demo_backend', 'demo/backend.c', dependencies: core_dep)

subdir('tests')
