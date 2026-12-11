{
  # Builds four addons into build/Release/:
  #   cpuid.node          baseline x86-64, CPU/OS feature detection
  #   pin.node            baseline x86-64, V8 BackingStore pin for async inputs
  #   abrotli_avx2.node   abrotli + bindings, AVX2 + BMI1/2
  #   abrotli_avx512.node abrotli + bindings, AVX2 + BMI1/2 + AVX-512
  # node/lib/loader.js picks the variant at load time.
  'variables': {
    'abrotli_sources': ['<!@(node node/tools/list-sources.js)'],
  },
  'target_defaults': {
    'defines': ['NAPI_VERSION=8'],
    'conditions': [
      ['OS=="win"', {
        'defines': ['_CRT_SECURE_NO_WARNINGS'],
      }],
      ['OS!="win"', {
        'cflags': ['-fvisibility=hidden'],
        'cflags!': ['-fno-exceptions'],
      }],
    ],
  },
  'targets': [
    {
      'target_name': 'cpuid',
      'sources': ['node/src/cpuid.c'],
      'include_dirs': ['c'],
    },
    {
      'target_name': 'pin',
      'sources': ['node/src/pin.cc'],
    },
    {
      'target_name': 'abrotli_avx2',
      'sources': ['<@(abrotli_sources)', 'node/src/addon.c'],
      'include_dirs': ['c/include', 'c'],
      'defines': ['ABROTLI_NODE_ISA="avx2"'],
      'conditions': [
        ['OS=="win"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['/arch:AVX2', '/D__BMI2__'],
            },
          },
        }, {
          'cflags': ['-O3', '-mavx2', '-mbmi', '-mbmi2'],
          'libraries': ['-lm'],
        }],
      ],
    },
    {
      'target_name': 'abrotli_avx512',
      'sources': ['<@(abrotli_sources)', 'node/src/addon.c'],
      'include_dirs': ['c/include', 'c'],
      'defines': ['ABROTLI_NODE_ISA="avx512"'],
      'conditions': [
        ['OS=="win"', {
          # MSVC has no AVX-512 VBMI switch; the VBMI decoder path stays off.
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['/arch:AVX512', '/D__BMI2__'],
            },
          },
        }, {
          'cflags': ['-O3', '-mavx2', '-mbmi', '-mbmi2', '-mavx512f',
                     '-mavx512bw', '-mavx512vl', '-mavx512dq',
                     '-mavx512vbmi'],
          'libraries': ['-lm'],
        }],
      ],
    },
  ],
}
