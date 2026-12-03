set(PLUGIN_TARGET StateDemo_lib) # Generated.

add_library(${PLUGIN_TARGET} STATIC)

# Your plug-in information goes here.
# ---
add_property(${PLUGIN_TARGET} TINY_COMPANY_NAME "tinyplug")
add_property(${PLUGIN_TARGET} TINY_COMPANY_WEBSITE "https://github.com/sketch-audio/tinyplug")
add_property(${PLUGIN_TARGET} TINY_COMPANY_EMAIL "info@tinyplug.com")

# These need to be four-character codes.
add_property(${PLUGIN_TARGET} TINY_FRAMEWORK_CODE "tiny")
add_property(${PLUGIN_TARGET} TINY_MANUFACTURER_CODE "Tiny") # At least one capital letter.
add_property(${PLUGIN_TARGET} TINY_PLUGIN_CODE "stat") # Must be unique per manufacturer code!

add_property(${PLUGIN_TARGET} TINY_PRODUCT_NAME "State Demo")
add_property(${PLUGIN_TARGET} TINY_PLUGIN_NAME "State Demo")
add_property(${PLUGIN_TARGET} TINY_PLUGIN_SHORT_NAME "StateDemo") # Must be <= 16 chars, for Pro Tools.

add_property(${PLUGIN_TARGET} TINY_BASE_FILENAME "StateDemo")
add_property(${PLUGIN_TARGET} TINY_BASE_IDENTIFIER "com.tinyplug.StateDemo")
add_property(${PLUGIN_TARGET} TINY_VERSION_STRING "1.0.0")
add_property(${PLUGIN_TARGET} TINY_BUILD_NUMBER "1")

add_property(${PLUGIN_TARGET} TINY_PLUGIN_WANTS_SIDECHAIN "false")
add_property(${PLUGIN_TARGET} TINY_PLUGIN_CAN_PROCESS_MONO "true")

# AAX
# See: AAX_Enums.h for possible values.
add_property(${PLUGIN_TARGET} TINY_AAX_CATEGORIES "AAX_ePlugInCategory_None")

# CLAP
# See: https://github.com/free-audio/clap/blob/main/include/clap/plugin-features.h
add_property(${PLUGIN_TARGET} TINY_CLAP_DESCRIPTION "Built with tinyplug.")
add_property(${PLUGIN_TARGET} TINY_CLAP_FEATURES "audio-effect;utility") # Don't put mono or stereo, the framework will do that for you!

# AUv2
add_property(${PLUGIN_TARGET} TINY_AUV2_VIEW_CLASS "StateDemo_viewFactory") # Audio Unit must have a unique view factory!
add_property(${PLUGIN_TARGET} TINY_AUV2_TYPE "aufx")

# VST3
# See: https://steinbergmedia.github.io/vst3_doc/vstinterfaces/namespaceSteinberg_1_1Vst_1_1PlugType.html
add_property(${PLUGIN_TARGET} TINY_VST3_SUBCATEGORIES "Fx")

# Presets
# The JSON in presets/ is the source: AUv2, AUv3 and CLAP list it, the editor's buttons load it, and the
# exporters below write it out as presets/out/*.tfx (AAX, copied into the bundle) and *.vstpreset (placed
# by an installer). Rerun them after changing a preset: build and run StateDemo_tfx_exporter and
# StateDemo_vstpreset_exporter. The editor's buttons take them in this order, from <tiny_presets.hpp>.
tiny_add_presets(${PLUGIN_TARGET} DIR presets FILES Pulse Offbeat Stutter FORMAT_DIR presets/out)
# ---

# Your plug-in's sources
# ---
target_sources(${PLUGIN_TARGET} PRIVATE
    source/models/meters.hpp
    source/models/params.hpp
    source/models/state.hpp
    source/models/view.hpp
    source/processor.cpp
    source/processor.hpp
)
# ---

# Generate your plug-in's `plug_info.hpp`
# ---
configure_plug_info(
    ${PLUGIN_TARGET}
    ${CMAKE_CURRENT_BINARY_DIR}/plug_info.hpp
)
configure_models(${PLUGIN_TARGET}) # <tiny_models.hpp> from source/models/
configure_plugin(${PLUGIN_TARGET}) # <tiny_plugin.hpp> from source/
# ---

target_include_directories(${PLUGIN_TARGET} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/source
    ${CMAKE_CURRENT_BINARY_DIR} # for plug_info.hpp
)
target_link_libraries(${PLUGIN_TARGET} PUBLIC ${TINY_PLUG_LIB}) # plugin headers expose framework types
tiny_add_editor(${PLUGIN_TARGET} # The editor, and what only it links; skipped in a headless build.
    SOURCES source/editor.cpp source/editor.hpp
    LINK ${TINY_UI_LIB}
)

# Build the wrappers
# ---
make_aax_plugin(${PLUGIN_TARGET})
make_auv2_plugin(${PLUGIN_TARGET}) # Skips build if not Apple.
make_auv3_plugin(${PLUGIN_TARGET})
make_clap_plugin(${PLUGIN_TARGET})
make_mpc_plugin(${PLUGIN_TARGET})
make_vst3_plugin(${PLUGIN_TARGET})
make_web_plugin(${PLUGIN_TARGET})

make_tfx_exporter(${PLUGIN_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/presets)
make_vstpreset_exporter(${PLUGIN_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/presets)
# ---
