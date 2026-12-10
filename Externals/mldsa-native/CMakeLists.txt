# Copyright 2026 Hinkage
# SPDX-License-Identifier: GPL-2.0-or-later
add_library(mldsa STATIC mldsa/mldsa_native.c)
target_include_directories(mldsa PUBLIC mldsa)
target_compile_definitions(mldsa
  PUBLIC
    MLD_CONFIG_PARAMETER_SET=65
    MLD_CONFIG_NAMESPACE_PREFIX=subspace_mldsa
    MLD_CONFIG_NO_KEYPAIR_API
    MLD_CONFIG_NO_SIGN_API
    MLD_CONFIG_NO_RANDOMIZED_API
  PRIVATE
    MLD_CONFIG_INTERNAL_API_QUALIFIER=static
)
dolphin_disable_warnings(mldsa)
