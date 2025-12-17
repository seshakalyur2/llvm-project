//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Miscellaneous utility functions used by CIR code-gen.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_CIR_CODEGEN_CIRGENUTILS_H
#define LLVM_CLANG_LIB_CIR_CODEGEN_CIRGENUTILS_H

#include "CIRGenBuilder.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/StringRef.h"

namespace clang::CIRGen {

template <typename... Operands>
mlir::Value emitIntrinsicCallOp(CIRGenBuilderTy &builder, mlir::Location loc,
                                const llvm::StringRef str,
                                const mlir::Type &resTy, Operands &&...op) {
  return cir::LLVMIntrinsicCallOp::create(builder, loc,
                                          builder.getStringAttr(str), resTy,
                                          std::forward<Operands>(op)...)
      .getResult();
}

} // namespace clang::CIRGen

#endif
