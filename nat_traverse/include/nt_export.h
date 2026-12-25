/*
 * nt_export.h - NT_API: the export/visibility annotation for the public API.
 *
 * Why this file exists
 * --------------------
 * `nat_traverse` is built **static** in this project (`add_library(nat_traverse STATIC ...)`),
 * and with a static archive there is no export set to control — every symbol is
 * available to whoever links it. That is fine, and it is how pitcher/catcher
 * consume the library today.
 *
 * It stops being fine the moment someone builds it with `-DNAT_TRAVERSE_SHARED=ON`
 * (see the `NAT_TRAVERSE_SHARED` option in CMakeLists.txt):
 *
 *   - On ELF/GCC the default is `-fvisibility=default` ⇒ **every** internal symbol
 *     (`ws_client_*`, `pal_*`, `ice_agent` internals, plus all of libjuice and kcp
 *     that got linked in) lands in the dynamic export table.
 *   - On Windows/MSVC a DLL built with no `__declspec(dllexport)` exports **nothing
 *     at all**, so the library would be unusable rather than merely noisy.
 *
 * Both failure modes are silent: you only find out from the consumer's linker.
 * So the annotation is applied to every public declaration, and the CMake option
 * compiles with `C_VISIBILITY_PRESET hidden`.
 *
 * How to use it
 * -------------
 * The public headers annotate their declarations with NT_API; nothing else is
 * required from a consumer. The two macros below are set by the build system and
 * must NOT be defined by hand by a consumer:
 *
 *   NT_SHARED           PUBLIC,  defined by CMake when NAT_TRAVERSE_SHARED=ON
 *   NT_BUILDING_LIBRARY PRIVATE, defined only inside the nat_traverse target
 *
 * When NT_SHARED is not defined (the static build, i.e. every in-tree consumer
 * today) NT_API expands to nothing and the headers behave exactly as before.
 */
#ifndef NT_EXPORT_H
#define NT_EXPORT_H

#if defined(NT_SHARED)
#  if defined(_WIN32) || defined(__CYGWIN__)
#    if defined(NT_BUILDING_LIBRARY)
#      define NT_API __declspec(dllexport)
#    else
#      define NT_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define NT_API __attribute__((visibility("default")))
#  else
#    define NT_API
#  endif
#else
#  define NT_API
#endif

#endif /* NT_EXPORT_H */
