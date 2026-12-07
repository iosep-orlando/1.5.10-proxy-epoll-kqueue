# Integración: procesos reales (proxy + backends) y sockets reales. Solo necesita Python 3.
python = find_program('python3', required: false)
if python.found()
  test('integration', python,
    args: [files('integration_test.py'), proxy_exe, backend_exe],
    suite: 'integration', timeout: 300, is_parallel: false)
endif

cmocka = dependency('cmocka', required: get_option('tests'))
if not cmocka.found()
  subdir_done()
endif

unit_tests = ['http_parser', 'router', 'backend_pool', 'config', 'buffer_pool', 'io_event']
foreach name : unit_tests
  exe = executable('test_' + name, 'test_' + name + '.c',
    dependencies: [core_dep, cmocka])
  test(name, exe, suite: 'unit', timeout: 60)
endforeach
