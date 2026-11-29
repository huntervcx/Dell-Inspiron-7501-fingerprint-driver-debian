# Unit tests of the goodixtls53xd driver and of the sigfm matcher.
# Synthetic data only. Run with `meson test` (suite: goodix53xd); under
# ASan/UBSan with `meson setup -Db_sanitize=address,undefined`
# (see docs/TESTING.md).

test_sigfm = executable('test-sigfm',
    'test-sigfm.cpp',
    include_directories: include_directories('../../libfprint'),
    dependencies: [opencv],
    link_with: [libsigfm],
)
test('sigfm', test_sigfm, suite: ['goodix53xd'], timeout: 300)

# C tests link against the private libraries, like libfprint's own unit tests.
# test-goodix53xd.c #includes the driver source to reach its static helpers.
goodix_test_cflags = ['-Wno-missing-prototypes', '-Wno-missing-declarations']

foreach t : ['goodix-proto', 'goodix53xd', 'sigfm-decision']
    exe = executable('test-' + t,
        'test-' + t + '.c',
        dependencies: [libfprint_private_dep] + optional_deps,
        include_directories: include_directories('../../libfprint'),
        c_args: goodix_test_cflags,
        link_with: [libfprint_drivers],
    )
    test(t, exe, suite: ['goodix53xd'], timeout: 300)
endforeach
