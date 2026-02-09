//===--- LLMFixit.h - LLM-based compilation error fixer ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares the -Ewarning LLM fix-it functionality.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_DRIVER_LLMFIXIT_H
#define LLVM_CLANG_DRIVER_LLMFIXIT_H

#include "llvm/ADT/StringRef.h"

namespace clang {
namespace driver {

/// Attempt to fix compilation errors using an LLM.
/// Reads the source file, sends it along with diagnostics to an LLM API,
/// and writes the corrected source back to the file.
///
/// Auto-detects provider from environment variables:
///   ANTHROPIC_API_KEY -> Anthropic (Claude)
///   OPENAI_API_KEY    -> OpenAI
///
/// Override with EWARNING_MODEL (model name) and EWARNING_API_URL (endpoint).
///
/// Returns true if the fix was applied successfully.
bool attemptLLMFix(llvm::StringRef SourceFile, llvm::StringRef Diagnostics);

/// Returns a fun retry message for the given attempt number (0-indexed).
const char *getRetryMessage(unsigned Attempt);

} // namespace driver
} // namespace clang

#endif // LLVM_CLANG_DRIVER_LLMFIXIT_H
