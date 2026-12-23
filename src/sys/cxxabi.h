/*
 * GCC 4.2 C++ ABI declarations (libstdc++ / libgcc_s).
 */
#ifndef CXXABI_H
#define CXXABI_H

#include <stdint.h>

enum { TI_UNKNOWN, TI_CLASS, TI_SI_CLASS, TI_VMI_CLASS, TI_ENUM };

/* the vtables the image's typeinfo objects point at (+8), X lines in libstdcxx.def */
extern uint32_t cxx_vt_class_type_info[16], cxx_vt_si_class_type_info[16], cxx_vt_vmi_class_type_info[16],
	cxx_vt_enum_type_info[16];

int cxx_typeinfo_kind(const void *ti);
const char *cxx_typeinfo_name(const void *ti);   /* mangled, without a leading '*' */
int cxx_typeinfo_equal(const void *a, const void *b);

/* Whether a handler for `catch_ti` catches an exception object of type
 * `thrown_ti` at *obj; on a match *obj becomes the address of the catch
 * type's subobject (a public, unambiguous base of the thrown class). */
int cxx_catch_matches(const void *catch_ti, const void *thrown_ti, void **obj);

/* std::terminate: logs `why` and stops the game. */
void cxx_terminate(const char *why) __attribute__((noreturn));

#endif
