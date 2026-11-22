idf_component_register(
    SRCS "ec11_lib.c"
    INCLUDE_DIRS "." "shim"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error)
