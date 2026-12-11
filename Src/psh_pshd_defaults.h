/*
 * Default paired pshd binary path and build ID for auto-bootstrap.
 * Packaging/build.py overwrites this file in the staged core build tree
 * with the exact release prefix/libexec/pshd and build digest.
 */
#ifndef PSH_PSHD_DEFAULTS_H
#define PSH_PSHD_DEFAULTS_H

#ifndef PSHD_DEFAULT_BIN
#define PSHD_DEFAULT_BIN ""
#endif
#ifndef PSHD_DEFAULT_BUILD_ID
#define PSHD_DEFAULT_BUILD_ID ""
#endif

#endif /* PSH_PSHD_DEFAULTS_H */
