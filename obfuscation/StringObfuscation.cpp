//===- StringObfuscation.cpp - String Obfuscation pass --------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file implements the string obfuscation pass
//
//===----------------------------------------------------------------------===//

#include "StringObfuscation.h"

#include "CryptoUtils.h"
#include "Utils.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include <vector>

using namespace llvm;
using namespace std;

#define DEBUG_TYPE "sobf"

STATISTIC(EncryptedStrings, "Strings encrypted");

namespace {
cl::opt<bool> StringObfuscation(
    "sobf", cl::init(false), cl::desc("Enable the string obfuscation pass"));

// Key size in bytes used to XOR every string
const size_t KeySize = 16;

// Check if a global is a candidate for encryption
bool isStringCandidate(GlobalVariable *GV) {
  if (!GV->hasInitializer() || !GV->isConstant())
    return false;

  // Only touch globals private to this module, external linkage globals may
  // be referenced by another module
  if (!GV->hasPrivateLinkage() && !GV->hasInternalLinkage())
    return false;

  // Skip compiler generated globals and comdats
  if (GV->getName().starts_with("llvm.") || GV->hasComdat())
    return false;

  // Skip globals placed in a special section, the encrypted bytes would end
  // up in the wrong place
  if (GV->hasSection())
    return false;

  // The global must be an array of bytes
  ArrayType *AT = dyn_cast<ArrayType>(GV->getValueType());
  if (!AT || !AT->getElementType()->isIntegerTy(8))
    return false;

  // Must be raw data, a ConstantArray may contain references to other values
  return isa<ConstantDataSequential>(GV->getInitializer()) &&
         cast<ConstantDataSequential>(GV->getInitializer())->isString();
}

// In annotation mode a string is encrypted if one of the functions using it
// is annotated
bool shouldEncrypt(GlobalVariable *GV) {
  if (StringObfuscation)
    return true;

  for (User *U : GV->users()) {
    // A global can be referenced through another global (e.g. an array of
    // string pointers), in that case the referencing function is not known
    // here, encrypt it
    if (!isa<Instruction>(U))
      return true;

    Function *F = cast<Instruction>(U)->getFunction();
    if (F && toObfuscate(false, F, "sobf"))
      return true;
  }
  return false;
}

// XOR the string with a random key and return the encrypted global with the
// key used
pair<GlobalVariable *, vector<uint8_t>> encryptString(GlobalVariable *GV) {
  LLVMContext &Ctx = GV->getContext();
  ConstantDataSequential *CDS =
      cast<ConstantDataSequential>(GV->getInitializer());

  StringRef Bytes = CDS->getAsString();
  vector<uint8_t> Key(KeySize);
  llvm::cryptoutils->get_bytes((char *)Key.data(), KeySize);

  vector<uint8_t> Encrypted;
  for (size_t i = 0; i < Bytes.size(); ++i)
    Encrypted.push_back(Bytes[i] ^ Key[i % KeySize]);

  // Keep the name and alignment, the encrypted global has to be writable
  Constant *Init = ConstantDataArray::get(Ctx, Encrypted);
  GlobalVariable *NewGV = new GlobalVariable(
      *GV->getParent(), GV->getValueType(), false, GV->getLinkage(), Init,
      GV->getName() + ".enc", nullptr, GV->getThreadLocalMode(),
      GV->getAddressSpace());
  NewGV->setAlignment(GV->getAlign());
  NewGV->takeName(GV);

  GV->replaceAllUsesWith(NewGV);
  GV->eraseFromParent();

  return {NewGV, Key};
}

// Create the function decrypting every encrypted string at startup
Function *createDecoder(Module &M,
                        const vector<pair<GlobalVariable *, vector<uint8_t>>> &Strings) {
  LLVMContext &Ctx = M.getContext();
  Type *I8Ty = Type::getInt8Ty(Ctx);
  Type *I64Ty = Type::getInt64Ty(Ctx);
  Type *PtrTy = PointerType::getUnqual(Ctx);

  FunctionCallee Decoder = M.getOrInsertFunction(
      ".sobf.decoder",
      FunctionType::get(Type::getVoidTy(Ctx), {PtrTy, I64Ty, PtrTy}, false));
  Function *F = cast<Function>(Decoder.getCallee());
  F->addFnAttr(Attribute::NoInline);
  F->addFnAttr(Attribute::OptimizeNone);
  F->setLinkage(GlobalValue::PrivateLinkage);

  // void .sobf.decoder(ptr str, i64 len, ptr key)
  Argument *Str = F->getArg(0);
  Argument *Len = F->getArg(1);
  Argument *Key = F->getArg(2);

  // entry:
  //   br label %loop
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *Loop = BasicBlock::Create(Ctx, "loop", F);
  BasicBlock *Body = BasicBlock::Create(Ctx, "body", F);
  BasicBlock *Exit = BasicBlock::Create(Ctx, "exit", F);
  BranchInst::Create(Loop, Entry);

  // loop:                                 ; %i goes from 0 to len
  //   %cond = icmp ult i64 %i, %len
  //   br i1 %cond, label %body, label %exit
  PHINode *Phi = PHINode::Create(I64Ty, 2, "i", Loop);
  Phi->addIncoming(ConstantInt::get(I64Ty, 0), Entry);

  ICmpInst *Cond = new ICmpInst(Loop, ICmpInst::ICMP_ULT, Phi, Len, "cond");
  BranchInst::Create(Body, Exit, Cond, Loop);

  // body:
  //   %p = gep i8, ptr %str, i64 %i
  //   %c = load i8, ptr %p
  //   %k = load i8, ptr %key, i64 %i % 16
  //   %x = xor i8 %c, %k
  //   store i8 %x, ptr %p
  //   %next = add i64 %i, 1
  //   br label %loop
  Value *P = GetElementPtrInst::Create(I8Ty, Str, Phi, "p", Body);
  Value *C = new LoadInst(I8Ty, P, "c", Body);
  Value *KOff = BinaryOperator::CreateURem(
      Phi, ConstantInt::get(I64Ty, KeySize), "koff", Body);
  Value *KP = GetElementPtrInst::Create(I8Ty, Key, KOff, "kp", Body);
  Value *K = new LoadInst(I8Ty, KP, "k", Body);
  Value *X = BinaryOperator::CreateXor(C, K, "x", Body);
  new StoreInst(X, P, Body);
  Value *Next = BinaryOperator::CreateAdd(Phi, ConstantInt::get(I64Ty, 1), "next", Body);
  Phi->addIncoming(Next, Body);
  BranchInst::Create(Loop, Body);

  // exit:
  //   ret void
  ReturnInst::Create(Ctx, Exit);

  return F;
}

// Create the constructor calling the decoder on every encrypted string
Function *createCtor(
    Module &M, Function *Decoder,
    const vector<pair<GlobalVariable *, vector<uint8_t>>> &Strings) {
  LLVMContext &Ctx = M.getContext();
  Type *PtrTy = PointerType::getUnqual(Ctx);

  FunctionCallee Ctor = M.getOrInsertFunction(
      ".sobf.ctor",
      FunctionType::get(Type::getVoidTy(Ctx), false));
  Function *F = cast<Function>(Ctor.getCallee());
  F->addFnAttr(Attribute::NoInline);
  F->setLinkage(GlobalValue::PrivateLinkage);

  IRBuilder<> B(BasicBlock::Create(Ctx, "entry", F));
  for (const auto &[GV, Key] : Strings) {
    // The key is stored in its own global next to the string it belongs to
    Constant *KeyGV = new GlobalVariable(
        M, ArrayType::get(Type::getInt8Ty(Ctx), KeySize), true,
        GlobalValue::PrivateLinkage, ConstantDataArray::get(Ctx, Key),
        GV->getName() + ".key");
    Value *Len = ConstantInt::get(
        Type::getInt64Ty(Ctx),
        GV->getValueType()->getArrayNumElements());
    B.CreateCall(Decoder, {GV, Len, KeyGV});
  }
  B.CreateRetVoid();

  // Run before any user defined constructor, those may read the strings
  appendToGlobalCtors(M, F, 65534);

  return F;
}

} // namespace

PreservedAnalyses StringObfuscationPass::run(Module &M,
                                             ModuleAnalysisManager &AM) {
  vector<pair<GlobalVariable *, vector<uint8_t>>> Strings;

  for (GlobalVariable &GV : make_early_inc_range(M.globals())) {
    if (!isStringCandidate(&GV) || !shouldEncrypt(&GV))
      continue;
    Strings.push_back(encryptString(&GV));
  }

  if (Strings.empty())
    return PreservedAnalyses::all();

  createCtor(M, createDecoder(M, Strings), Strings);
  EncryptedStrings += Strings.size();
  return PreservedAnalyses::none();
}
