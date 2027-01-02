project(
    'simple http server',
    'c',
    license: 'MIT',
    meson_version: '>=1.10.0',
    default_options: {
        'buildtype': 'release',
        'optimization': '3',
        'c_std': ['gnu23', 'gnu2x'],
        'warning_level': '3',
        'werror': true,
        'b_ndebug': 'if-release',
    },
    version: '3.5.1',
)

deps = []
compile_flags = [
    '-D_SIMPLE_SERVER_PROGRAM_NAME=' + meson.project_name(),
    '-D_SIMPLE_SERVER_VERSION_STRING=' + meson.project_version(),
]

deps += dependency('threads')

secure_option = get_option('secure')

openssl_dep = dependency(
    'openssl',
    required: secure_option,
    version: ['>=3.0', '<5'],
)

if secure_option.allowed() and openssl_dep.found()

    deps += openssl_dep

    openssl_version = openssl_dep.version()[0]

    if openssl_version == '3'
        #note we do some openssl 3 specific checks here

        cc = meson.get_compiler('c')

        has_newer_sha_functions = cc.check_header(
            'openssl/evp.h',
            dependencies: [openssl_dep],
        )

    elif openssl_version == '4'
        #note we do some openssl 4 specific checks here

        has_newer_sha_functions = true
    else
        error('Unsupported openssl version: ' + openssl_version + ' full: ' + openssl_dep.version())
    endif


    compile_flags += '-D_SIMPLE_SERVER_USE_OPENSSL_FOR_HASHING'
    compile_flags += '-D_SIMPLE_SERVER_USE_OPENSSL'
    compile_flags += ('-D_SIMPLE_SERVER_OPENSSL_VERSION=' + openssl_version)

    if not has_newer_sha_functions
        compile_flags += '-D_SIMPLE_SERVER_USE_DEPRECATED_OPENSSL_SHA_FUNCTIONS'
    endif



else
    compile_flags += '-D_SIMPLE_SERVER_SECURE_DISABLED'
endif

other_features_dict = {
    'bcrypt': false,
    'pam': false,
    'http3': false,
}

other_features = get_option('other_features')

foreach other_feature : other_features
    other_features_dict = (
        other_features_dict + {
            other_feature: true,
        }
    )
endforeach


libbcrypt_dep = dependency(
    'libbcrypt',
    required: other_features_dict['bcrypt'],
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

if libbcrypt_dep.found()
    deps += libbcrypt_dep
    compile_flags += '-D_SIMPLE_SERVER_HAVE_BCRYPT'
endif

pam_dep = dependency(
    'pam',
    required: other_features_dict['pam'],
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

if pam_dep.found()
    pam_misc_dep = dependency(
        'pam_misc',
        required: other_features_dict['pam'],
        allow_fallback: true,
        version: ['>=1.0.0', '<2'],
    )
    if pam_misc_dep.found()
        deps += [pam_dep, pam_misc_dep]
        compile_flags += '-D_SIMPLE_SERVER_HAVE_PAM'
    endif

endif

quic_implementation = 'none'

if secure_option.allowed() and openssl_dep.found()

    openssl_version = openssl_dep.version()[0]

    if openssl_version == '3' or openssl_version == '4'
        #note we do some openssl 3 or 4 specific checks here (maybe we need to split this in the future)

        cc = meson.get_compiler('c')

        has_openssl_quic_header = cc.check_header(
            'openssl/quic.h',
            dependencies: [openssl_dep],
        )

        if has_openssl_quic_header

            openssl_quic_compiles = cc.compiles(
                '''
#include <openssl/quic.h>

#ifdef OPENSSL_NO_QUIC
#error 'no QUIC support'
#endif

void test(void){
    (void)OSSL_QUIC_server_method();
}
''',
                dependencies: [openssl_dep],
            )
            if openssl_quic_compiles

                deps += openssl_dep
                quic_implementation = 'openssl'
            else
                error(
                    'openssl has QUIC headers but the example wan\'t compile, this is likely a check error'
                )
            endif
        endif

    else
        error('Unsupported openssl version: ' + openssl_version + ' full: ' + openssl_dep.version())
    endif



endif

if secure_option.allowed() and quic_implementation == 'none'

    ngtcp2_dep = dependency(
        'libngtcp2',
        required: other_features_dict['http3'],
        allow_fallback: false,
        version: ['>=1.0.0', '<2'],
    )

    if ngtcp2_dep.found()

        libngtcp2_crypto_ossl_dep = dependency(
            'libngtcp2_crypto_ossl',
            required: other_features_dict['http3'],
            allow_fallback: false,
            version: ['>=1.0.0', '<2'],
        )
        # note can we use libngtcp2_crypto without openssl? cause when we use ngtcp2 for the quic implemantation we useally don#t want openssl to be used internally (libngtcp2_crypto supports multiple crypto backends, but debian / ubuntu only has libngtcp2_crypto_gnutls, should we use that?)

        if libngtcp2_crypto_ossl_dep.found()
            deps += [libngtcp2_crypto_ossl_dep, ngtcp2_dep]
            quic_implementation = 'ngtcp2'
        endif
    endif


endif

if quic_implementation != 'none'
    message('using ' + quic_implementation + ' to provide QUIC / HTTP/3 support')
    if secure_option.disabled()
        error('can\'t provide http3, when secure is disabled')
    endif
endif

if quic_implementation == 'none'
    if other_features_dict['http3']
        error('We need a QUIC implementation if that feature is required')
    endif
elif quic_implementation == 'openssl'
    compile_flags += ['-D_SIMPLE_SERVER_QUIC_AVAILABLE', '-D_SIMPLE_SERVER_QUIC_IMPLEMENTATION=0']
elif quic_implementation == 'ngtcp2'
    compile_flags += ['-D_SIMPLE_SERVER_QUIC_AVAILABLE', '-D_SIMPLE_SERVER_QUIC_IMPLEMENTATION=1']
else
    error('Unsupported QUIC implementation: ' + quic_implementation)
endif


compression_features_dict = {
    'zstd': false,
    'br': false,
    'deflate': false,
    'gzip': false,
    'compress': false,
}

compression_features = get_option('compression_features')

foreach compression_feature : compression_features
    compression_features_dict = (
        compression_features_dict + {
            compression_feature: true,
        }
    )
endforeach


zlib_dep = dependency(
    'zlib',
    required: compression_features_dict['gzip'] or compression_features_dict['deflate'],
    version: ['>=1.0.0', '<2'],
)

if zlib_dep.found()
    deps += zlib_dep
    compile_flags += '-D_SIMPLE_SERVER_COMPRESSION_SUPPORT_GZIP'
    compile_flags += '-D_SIMPLE_SERVER_COMPRESSION_SUPPORT_DEFLATE'
endif

brotli_dep = dependency(
    'brotli',
    'libbrotlienc',
    required: compression_features_dict['br'],
    version: ['>=1.0.0', '<2'],
)

if brotli_dep.found()
    deps += brotli_dep
    compile_flags += '-D_SIMPLE_SERVER_COMPRESSION_SUPPORT_BR'
endif

zstd_dep = dependency(
    'libzstd',
    required: compression_features_dict['zstd'],
    version: ['>=1.0.0', '<2'],
)

if zstd_dep.found()
    deps += zstd_dep
    compile_flags += '-D_SIMPLE_SERVER_COMPRESSION_SUPPORT_ZSTD'
endif

lzws_dep = dependency(
    'lzws',
    required: compression_features_dict['compress'],
    version: ['>=1.0.0', '<2'],
)

if lzws_dep.found()
    deps += lzws_dep
    compile_flags += '-D_SIMPLE_SERVER_COMPRESSION_SUPPORT_COMPRESS'
endif


deps += dependency(
    'libutf8proc',
    allow_fallback: true,
    default_options: {
        'tests': 'disabled',
    },
    version: ['>=2.0.0', '<3'],
)

deps += dependency(
    'cwalk',
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

deps += dependency(
    'tvec.h',
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

deps += dependency(
    'trtti',
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

deps += dependency(
    'tmap.h',
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)

deps += dependency(
    'tstr.h',
    allow_fallback: true,
    default_options: {
        'static_string_modification_behavior': 'error',
    },
    version: ['>=1.0.0', '<2'],
)

deps += dependency(
    'tjson',
    allow_fallback: true,
    default_options: {
        'tests': get_option('tests'),
    },
    version: ['>=1.0.0', '<2'],
)



deps += dependency(
    'tstr_builder',
    allow_fallback: true,
    version: ['>=1.0.0', '<2'],
)


cc = meson.get_compiler('c')

deps += cc.find_library(
    'm',
    required: false,
)

internal_c_args = []

internal_c_args += cc.get_supported_arguments(
    '-Wassign-enum',
    '-Wenum-conversion',
    '-Wenum-switch',
    '-fstrict-enums',
    '-Wenum-identifier',
    '-Wenum-compare',
    '-Wenum-enum-conversion',
    '-Wenum-float-conversion',
    '-Wenum-too-large',
    '-Wenum-compare-switch',
    '-Wenum-compare-conditional',
    '-fno-strict-aliasing',
    '-Wpointer-arith',
    '-Wmissing-declarations',
    '-Wformat=2',
    '-Wstrict-prototypes',
    '-Wmissing-prototypes',
    '-Wnested-externs',
    '-Wold-style-definition',
    '-Wundef',
    '-Wunused',
    '-Wcast-align',
    '-Wmissing-noreturn',
    '-Wmissing-format-attribute',
    '-Wmissing-include-dirs',
    '-Wlogical-op',
    '-Wignored-qualifiers',
    '-Werror=redundant-decls',
    '-Werror=implicit',
    '-Werror=nonnull',
    '-Werror=init-self',
    '-Werror=main',
    '-Werror=missing-braces',
    '-Werror=sequence-point',
    '-Werror=return-type',
    '-Werror=trigraphs',
    '-Werror=array-bounds',
    '-Werror=write-strings',
    '-Werror=address',
    '-Werror=int-to-pointer-cast',
    '-Werror=pointer-to-int-cast',
    '-Werror=empty-body',
    '-Werror=write-strings',
    '-Werror=strict-aliasing',
    '-Wsign-compare',
    '-Wno-cast-function-type',
    '-Wunused-parameter',
    '-Wmissing-field-initializers',
    '-Wtype-limits',
    '-Wshadow',
    '-Wfloat-conversion',
    '-Wno-nullability-extension',
    '-Wno-nullability-completeness',
    '-Wcast-qual',
    '-Wwrite-strings',
    '-Wdiscarded-qualifiers',
    '-Wconversion',
    '-Wsign-conversion',
    '-Waddress',
    '-Wfloat-equal',
)

if cc.get_id() == 'gcc'
    internal_c_args += cc.get_supported_arguments('-Wno-format-nonliteral')

    if get_option('buildtype') == 'release'
        # wait for the fix of https://gcc.gnu.org/bugzilla/show_bug.cgi?id=124151
        #to land in the gcc the Ci uses, after that disable that
        internal_c_args += cc.get_supported_arguments('-fno-tree-sra')
    endif

endif

# use DYNAMIC_HPACK_TABLE_FORTIFIED if we are in the debug mode and have coverage enabled, otherwise not
if get_option('buildtype') == 'debug' and get_option('b_coverage') == true
    compile_flags += '-D_SIMPLE_SERVER_DYNAMIC_HPACK_TABLE_FORTIFIED=1'
    internal_c_args += '-DTJSON_STRONGLY_TYPED_MOVE'
else
    compile_flags += '-D_SIMPLE_SERVER_DYNAMIC_HPACK_TABLE_FORTIFIED=0'
endif

subdir('tools/helper')

deps += all_variants_dep
deps += generated_hpack_huffman_dep
deps += generated_hpack_dep

src_files = []
inc_dirs = []

subdir('src')

http_server_lib = library(
    'http_server',
    src_files,
    dependencies: deps,
    include_directories: inc_dirs,
    c_args: [compile_flags, internal_c_args],
)

http_server_dep = declare_dependency(
    link_with: http_server_lib,
    include_directories: inc_dirs,
    compile_args: [compile_flags],
    dependencies: deps,
    version: meson.project_version(),
)

## mark as unusable
compile_flags = {
    'don\'t_use': true,
}

executable(
    'server',
    files('src/main.c'),
    c_args: [internal_c_args],
    dependencies: [http_server_dep],
)

if get_option('tests')
    subdir('tests')
endif
