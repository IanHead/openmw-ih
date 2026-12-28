# Spoken dialogue: a Rust library, and the model it reads. Left out if there is no Rust.
option(OPENMW_SPEECH "Speak the dialogue with made voices (needs Rust's cargo, downloads the model)" ON)
if (NOT OPENMW_SPEECH)
    return()
endif()
find_program(CARGO cargo HINTS "$ENV{HOME}/.cargo/bin")
find_package(Python3 COMPONENTS Interpreter QUIET)
if (NOT CARGO OR NOT Python3_Interpreter_FOUND)
    message(STATUS "Spoken dialogue is left out: it needs cargo and Python 3")
    return()
endif()

set(SPEECH_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/target")
if (WIN32)
    set(SPEECH_TRIPLE x86_64-pc-windows-msvc)
    set(SPEECH_ARGS --target ${SPEECH_TRIPLE})
    set(SPEECH_LIBRARY "${SPEECH_TARGET_DIR}/${SPEECH_TRIPLE}/release/openmw_speech.lib")
    set(SPEECH_SYSTEM ws2_32 userenv ntdll bcrypt)
else()
    set(SPEECH_LIBRARY "${SPEECH_TARGET_DIR}/release/libopenmw_speech.a")
    set(SPEECH_SYSTEM ${CMAKE_DL_LIBS} pthread m)
endif()

file(GLOB SPEECH_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.rs")
# In the source directory, where cargo finds .cargo/config.toml.
add_custom_command(OUTPUT "${SPEECH_LIBRARY}"
    COMMAND ${CMAKE_COMMAND} -E env --unset=RUSTFLAGS "CARGO_TARGET_DIR=${SPEECH_TARGET_DIR}"
        "${CARGO}" build --release --locked --lib ${SPEECH_ARGS}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS ${SPEECH_SOURCES} Cargo.toml Cargo.lock .cargo/config.toml
    COMMENT "Building the speech library" VERBATIM)

set(SPEECH_RESOURCES "${OpenMW_BINARY_DIR}/resources/speech")
set(SPEECH_MODEL "${SPEECH_RESOURCES}/model.safetensors")
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data/model.safetensors")
    set(SPEECH_GET ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data" "${SPEECH_RESOURCES}")
else()
    set(SPEECH_GET "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/getmodel.py" "${SPEECH_RESOURCES}")
endif()
add_custom_command(OUTPUT "${SPEECH_MODEL}"
    COMMAND ${SPEECH_GET}
    COMMAND ${CMAKE_COMMAND} -E touch "${SPEECH_MODEL}"
    DEPENDS getmodel.py
    COMMENT "Getting the speech model" VERBATIM)

add_custom_target(openmw-speech-files ALL DEPENDS "${SPEECH_LIBRARY}" "${SPEECH_MODEL}")
foreach (file voices.txt loudness.txt pronunciation.txt CREDITS.md LICENSES.txt)
    configure_file(${file} "${SPEECH_RESOURCES}/${file}" COPYONLY)
endforeach()

add_library(openmw-speech INTERFACE)
add_dependencies(openmw-speech openmw-speech-files)
target_include_directories(openmw-speech INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(openmw-speech INTERFACE OPENMW_HAS_SPEECH)
target_link_libraries(openmw-speech INTERFACE "${SPEECH_LIBRARY}" ${SPEECH_SYSTEM})
