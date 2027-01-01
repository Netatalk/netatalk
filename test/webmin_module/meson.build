if perl.found()
    test(
        'webmin CGI endpoints',
        perl,
        args: [
            files('test_webmin_cgi.t'),
            meson.project_source_root() / 'contrib/webmin_module',
        ],
        protocol: 'tap',
        suite: 'perl',
    )
endif
