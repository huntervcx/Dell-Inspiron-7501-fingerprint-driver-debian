sigfm_sources = ['sigfm.cpp']

opencv = dependency('opencv4', required: true)

libsigfm = static_library('sigfm',
        sigfm_sources,
        dependencies: [opencv],
)

# Offline replay of a raw capture session through the goodixtls53xd pipeline
# (preprocessing + matcher + decision rule), to tune or check changes without
# touching the sensor. See tools/README in the project repository.
sigfm_replay53xd = executable('sigfm-replay53xd', ['./replay53xd.cpp'],
        dependencies: [opencv],
        link_with: [libsigfm],
)
