//===- StringObfuscation.h - String Obfuscation pass -----------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains includes and defines for the string obfuscation pass
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_OBFUSCATION_STRINGOBFUSCATION_H
#define LLVM_OBFUSCATION_STRINGOBFUSCATION_H

#include "llvm/IR/PassManager.h"

namespace llvm {
class StringObfuscationPass : public PassInfoMixin<StringObfuscationPass> {
public:
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM);
  static bool isRequired() { return true; }
};
} // namespace llvm

#endif
