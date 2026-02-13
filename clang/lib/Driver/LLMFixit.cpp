//===--- LLMFixit.cpp - LLM-based compilation error fixer -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/Driver/LLMFixit.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include <unistd.h>

using namespace llvm;

namespace {

enum class LLMProvider { Anthropic, OpenAI };

struct ProviderConfig {
  LLMProvider Provider;
  std::string APIKey;
  std::string APIURL;
  std::string Model;
};

std::optional<ProviderConfig> detectProvider() {
  ProviderConfig Config;

  const char *CustomURL = ::getenv("EWARNING_API_URL");
  const char *CustomModel = ::getenv("EWARNING_MODEL");

  if (const char *Key = ::getenv("ANTHROPIC_API_KEY")) {
    Config.Provider = LLMProvider::Anthropic;
    Config.APIKey = Key;
    Config.APIURL = CustomURL ? CustomURL : "https://api.anthropic.com/v1/messages";
    Config.Model = CustomModel ? CustomModel : "claude-sonnet-4-5-20250929";
    return Config;
  }

  if (const char *Key = ::getenv("OPENAI_API_KEY")) {
    Config.Provider = LLMProvider::OpenAI;
    Config.APIKey = Key;
    Config.APIURL = CustomURL ? CustomURL : "https://api.openai.com/v1/chat/completions";
    Config.Model = CustomModel ? CustomModel : "gpt-4o";
    return Config;
  }

  return std::nullopt;
}

std::string buildRequestJSON(const ProviderConfig &Config, StringRef Source,
                             StringRef Diagnostics) {
  std::string SystemText =
      "You are a compiler error fixer. You receive a source file and its "
      "compilation errors. You MUST output ONLY the complete corrected source "
      "file. Rules:\n"
      "- Output the ENTIRE file with fixes applied, not just the changed parts\n"
      "- Do NOT wrap the output in markdown code fences (no ```)\n"
      "- Do NOT include any explanation, commentary, or prose\n"
      "- Do NOT add comments explaining what you changed\n"
      "- Your output will be written directly to the source file and compiled, "
      "so it must be valid, compilable code and nothing else";

  std::string UserText =
      ("The following source file failed to compile. Fix ALL errors and return "
       "the complete corrected file.\n\n"
       "=== COMPILATION ERRORS ===\n" +
       Diagnostics + "\n\n=== SOURCE CODE ===\n" + Source)
          .str();

  json::Object SystemMessage{{"role", "system"}, {"content", SystemText}};
  json::Object UserMessage{{"role", "user"}, {"content", UserText}};
  json::Array Messages;
  if (Config.Provider == LLMProvider::Anthropic) {
    // Anthropic uses a top-level "system" field, not a system message in the array
    Messages.push_back(json::Value(std::move(UserMessage)));
    json::Object Root{{"model", Config.Model},
                      {"max_tokens", 16384},
                      {"system", SystemText},
                      {"messages", std::move(Messages)}};
    std::string Result;
    raw_string_ostream OS(Result);
    OS << json::Value(std::move(Root));
    return Result;
  }

  // OpenAI format: system message in the array
  Messages.push_back(json::Value(std::move(SystemMessage)));
  Messages.push_back(json::Value(std::move(UserMessage)));
  json::Object Root{{"model", Config.Model},
                    {"max_tokens", 16384},
                    {"messages", std::move(Messages)}};

  std::string Result;
  raw_string_ostream OS(Result);
  OS << json::Value(std::move(Root));
  return Result;
}

std::optional<std::string> extractResponseText(const ProviderConfig &Config,
                                               StringRef ResponseBody) {
  Expected<json::Value> Parsed = json::parse(ResponseBody);
  if (!Parsed) {
    consumeError(Parsed.takeError());
    return std::nullopt;
  }

  json::Object *Root = Parsed->getAsObject();
  if (!Root)
    return std::nullopt;

  if (Config.Provider == LLMProvider::Anthropic) {
    // Response: { "content": [ { "text": "..." } ] }
    json::Array *Content = Root->getArray("content");
    if (!Content || Content->empty())
      return std::nullopt;
    json::Object *First = (*Content)[0].getAsObject();
    if (!First)
      return std::nullopt;
    std::optional<StringRef> Text = First->getString("text");
    if (!Text)
      return std::nullopt;
    return Text->str();
  }

  // OpenAI: { "choices": [ { "message": { "content": "..." } } ] }
  json::Array *Choices = Root->getArray("choices");
  if (!Choices || Choices->empty())
    return std::nullopt;
  json::Object *First = (*Choices)[0].getAsObject();
  if (!First)
    return std::nullopt;
  json::Object *Message = First->getObject("message");
  if (!Message)
    return std::nullopt;
  std::optional<StringRef> Text = Message->getString("content");
  if (!Text)
    return std::nullopt;
  return Text->str();
}

/// Strip markdown code fences if the LLM ignored our instructions.
std::string stripMarkdownFences(StringRef Code) {
  StringRef Trimmed = Code.trim();

  // Check for opening fence: ```<optional language>\n
  if (Trimmed.starts_with("```")) {
    // Skip past the opening fence line
    size_t FirstNewline = Trimmed.find('\n');
    if (FirstNewline != StringRef::npos)
      Trimmed = Trimmed.substr(FirstNewline + 1);
  }

  // Check for closing fence
  if (Trimmed.ends_with("```"))
    Trimmed = Trimmed.drop_back(3).rtrim();

  return Trimmed.str();
}

} // anonymous namespace

namespace clang {
namespace driver {

bool attemptLLMFix(StringRef SourceFile, StringRef Diagnostics) {
  auto MaybeConfig = detectProvider();
  if (!MaybeConfig) {
    errs() << "error: -Ewarning requires ANTHROPIC_API_KEY or OPENAI_API_KEY "
              "environment variable\n";
    return false;
  }
  const ProviderConfig &Config = *MaybeConfig;

  // Read source file
  ErrorOr<std::unique_ptr<MemoryBuffer>> SourceBuf =
      MemoryBuffer::getFile(SourceFile);
  if (!SourceBuf) {
    errs() << "error: -Ewarning: could not read source file: " << SourceFile
           << "\n";
    return false;
  }
  StringRef Source = (*SourceBuf)->getBuffer();

  // Find curl
  ErrorOr<std::string> CurlPath = sys::findProgramByName("curl");
  if (!CurlPath) {
    errs() << "error: -Ewarning: curl not found in PATH\n";
    return false;
  }

  // Build request JSON
  std::string RequestJSON = buildRequestJSON(Config, Source, Diagnostics);

  // Write request to temp file
  SmallString<128> RequestPath;
  int RequestFD;
  if (sys::fs::createTemporaryFile("ewarning-req", "json", RequestFD,
                                   RequestPath)) {
    errs() << "error: -Ewarning: could not create temp file for request\n";
    return false;
  }
  {
    raw_fd_ostream RequestFile(RequestFD, /*shouldClose=*/true);
    RequestFile << RequestJSON;
  }

  // Create temp file for response
  SmallString<128> ResponsePath;
  int ResponseFD;
  if (sys::fs::createTemporaryFile("ewarning-resp", "json", ResponseFD,
                                   ResponsePath)) {
    sys::fs::remove(RequestPath);
    errs() << "error: -Ewarning: could not create temp file for response\n";
    return false;
  }
  ::close(ResponseFD);

  // Build curl arguments
  SmallVector<StringRef, 16> CurlArgs;
  CurlArgs.push_back(*CurlPath);
  CurlArgs.push_back("-s");
  CurlArgs.push_back("-X");
  CurlArgs.push_back("POST");
  CurlArgs.push_back(Config.APIURL);

  std::string ContentTypeHeader = "Content-Type: application/json";
  CurlArgs.push_back("-H");
  CurlArgs.push_back(ContentTypeHeader);

  std::string AuthHeader;
  std::string AnthropicVersionHeader;
  if (Config.Provider == LLMProvider::Anthropic) {
    AuthHeader = ("x-api-key: " + Config.APIKey);
    AnthropicVersionHeader = "anthropic-version: 2023-06-01";
    CurlArgs.push_back("-H");
    CurlArgs.push_back(AuthHeader);
    CurlArgs.push_back("-H");
    CurlArgs.push_back(AnthropicVersionHeader);
  } else {
    AuthHeader = ("Authorization: Bearer " + Config.APIKey);
    CurlArgs.push_back("-H");
    CurlArgs.push_back(AuthHeader);
  }

  std::string DataArg = ("@" + RequestPath).str();
  CurlArgs.push_back("-d");
  CurlArgs.push_back(DataArg);
  CurlArgs.push_back("-o");
  CurlArgs.push_back(ResponsePath);

  // Execute curl
  std::string ErrMsg;
  int CurlRes =
      sys::ExecuteAndWait(*CurlPath, CurlArgs, std::nullopt, {}, 120, 0,
                          &ErrMsg);

  sys::fs::remove(RequestPath);

  if (CurlRes != 0) {
    sys::fs::remove(ResponsePath);
    errs() << "error: -Ewarning: API call failed";
    if (!ErrMsg.empty())
      errs() << ": " << ErrMsg;
    errs() << "\n";
    return false;
  }

  // Read response
  ErrorOr<std::unique_ptr<MemoryBuffer>> ResponseBuf =
      MemoryBuffer::getFile(ResponsePath);
  sys::fs::remove(ResponsePath);
  if (!ResponseBuf) {
    errs() << "error: -Ewarning: could not read API response\n";
    return false;
  }

  // Extract fixed code from response, stripping markdown fences if present
  std::optional<std::string> RawCode =
      extractResponseText(Config, (*ResponseBuf)->getBuffer());
  if (!RawCode) {
    errs() << "error: -Ewarning: could not parse API response\n";
    errs() << "  Response: " << (*ResponseBuf)->getBuffer() << "\n";
    return false;
  }

  std::string FixedCode = stripMarkdownFences(*RawCode);

  if (FixedCode.empty()) {
    errs() << "error: -Ewarning: LLM returned empty response\n";
    return false;
  }

  // Write fixed code back to source file
  std::error_code EC;
  raw_fd_ostream OutFile(SourceFile, EC, sys::fs::OF_None);
  if (EC) {
    errs() << "error: -Ewarning: could not write to " << SourceFile << ": "
           << EC.message() << "\n";
    return false;
  }
  OutFile << FixedCode;
  OutFile.close();

  return true;
}

const char *getRetryMessage(unsigned Attempt) {
  static const char *Messages[] = {
      "Hmm, that didn't compile. Let me take a look...",
      "OK I see the issue, trying a different approach...",
      "Third time's the charm, right?",
      "I've seen worse code... actually, no I haven't. Fixing...",
      "Last attempt, I promise this will work (probably)...",
  };
  constexpr unsigned NumMessages = sizeof(Messages) / sizeof(Messages[0]);
  return Messages[Attempt < NumMessages ? Attempt : NumMessages - 1];
}

} // namespace driver
} // namespace clang
