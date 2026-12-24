getzones_reply_test = executable(
    'getzones_reply_test',
    'test_getzones.c',
    include_directories: root_includes,
    dependencies: getzones_deps,
    link_with: libatalk,
    install: false,
)

test('getzones zone list reply', getzones_reply_test, suite: 'unit')
