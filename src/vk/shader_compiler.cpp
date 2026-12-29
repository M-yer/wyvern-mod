#include "shader_compiler.h"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <cstdlib>
#include <regex>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace wyvern::vk {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

void ensureGlslangInitialized() {
  static std::once_flag once;
  std::call_once(once, []() { glslang::InitializeProcess(); });
}

std::string trim(const std::string &s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool isOpaqueTypeToken(const std::string &tok) {
  return tok.find("sampler") != std::string::npos ||
         tok.find("image") != std::string::npos ||
         tok.find("atomic_uint") != std::string::npos ||
         tok.find("subpassInput") != std::string::npos;
}

uint32_t uniformBindingForStage(ShaderStage stage) {
  return stage == ShaderStage::Fragment ? kBgfxFragmentUniformBinding : kBgfxVertexUniformBinding;
}

uint32_t samplerBaseForStage(ShaderStage stage) {
  return stage == ShaderStage::Fragment ? kBgfxFragmentSamplerBindingBase : kBgfxVertexSamplerBindingBase;
}

// Extracts the declared identifier name from a simple GLSL declaration like `highp vec4 u_foo[2];`.
std::string extractDeclaredName(const std::string &decl) {
  std::string s = decl;
  const size_t semi = s.find(';');
  if (semi != std::string::npos) s.resize(semi);
  const size_t eq = s.find('=');
  if (eq != std::string::npos) s.resize(eq);
  const size_t br = s.find('[');
  if (br != std::string::npos) s.resize(br);
  s = trim(s);
  size_t pos = s.size();
  while (pos > 0 && (std::isalnum(static_cast<unsigned char>(s[pos - 1])) || s[pos - 1] == '_')) {
    --pos;
  }
  return s.substr(pos);
}

bool containsWord(const std::string &text, const std::string &word) {
  size_t pos = 0;
  while ((pos = text.find(word, pos)) != std::string::npos) {
    const bool leftOk = (pos == 0) || !(std::isalnum(static_cast<unsigned char>(text[pos - 1])) || text[pos - 1] == '_');
    const size_t end = pos + word.size();
    const bool rightOk = (end == text.size()) || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_');
    if (leftOk && rightOk) return true;
    pos = end;
  }
  return false;
}

void replaceWord(std::string &text, const std::string &from, const std::string &to) {
  size_t pos = 0;
  while ((pos = text.find(from, pos)) != std::string::npos) {
    const bool leftOk = (pos == 0) || !(std::isalnum(static_cast<unsigned char>(text[pos - 1])) || text[pos - 1] == '_');
    const size_t end = pos + from.size();
    const bool rightOk = (end == text.size()) || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_');
    if (leftOk && rightOk) {
      text.replace(pos, from.size(), to);
      pos += to.size();
    } else {
      pos = end;
    }
  }
}

EShLanguage toGlslangStage(ShaderStage stage) {
  switch (stage) {
    case ShaderStage::Vertex: return EShLangVertex;
    case ShaderStage::Fragment: return EShLangFragment;
    case ShaderStage::Compute: return EShLangCompute;
    default: return EShLangCount;
  }
}

bool hasConditionalOrMacroDirective(const std::string &source) {
  size_t i = 0;
  const size_t n = source.size();
  while (i < n) {
    while (i < n && (source[i] == ' ' || source[i] == '\t' || source[i] == '\r')) ++i;
    if (i < n && source[i] == '#') {
      size_t j = i + 1;
      while (j < n && (source[j] == ' ' || source[j] == '\t')) ++j;
      size_t k = j;
      while (k < n && std::isalpha(static_cast<unsigned char>(source[k]))) ++k;
      const std::string_view dir(source.data() + j, k - j);
      if (dir == "if" || dir == "ifdef" || dir == "ifndef" || dir == "elif" ||
          dir == "else" || dir == "endif" || dir == "define" || dir == "undef") {
        return true;
      }
    }
    i = source.find('\n', i);
    if (i == std::string::npos) break;
    ++i;
  }
  return false;
}

std::string stripExtensionDirectives(const std::string &source) {
  std::string out;
  out.reserve(source.size());
  size_t i = 0;
  const size_t n = source.size();
  while (i < n) {
    size_t lineEnd = source.find('\n', i);
    const size_t next = (lineEnd == std::string::npos) ? n : lineEnd + 1;
    size_t p = i;
    while (p < next && (source[p] == ' ' || source[p] == '\t')) ++p;
    bool isExt = false;
    if (p < next && source[p] == '#') {
      size_t j = p + 1;
      while (j < next && (source[j] == ' ' || source[j] == '\t')) ++j;
      if (next - j >= 9 && source.compare(j, 9, "extension") == 0 &&
          (j + 9 == next || !std::isalnum(static_cast<unsigned char>(source[j + 9])))) {
        isExt = true;
      }
    }
    if (isExt) {
      if (lineEnd != std::string::npos) out.push_back('\n');
    } else {
      out.append(source, i, next - i);
    }
    i = next;
  }
  return out;
}

std::string preprocessGlslEsIfNeeded(const std::string &source, ShaderStage stage) {
  if (!hasConditionalOrMacroDirective(source)) return source;
  const EShLanguage lang = toGlslangStage(stage);
  if (lang == EShLangCount) return source;
  ensureGlslangInitialized();

  const std::string cleaned = stripExtensionDirectives(source);
  const char *ptr = cleaned.c_str();
  const int len = static_cast<int>(cleaned.size());

  glslang::TShader shader(lang);
  shader.setStringsWithLengths(&ptr, &len, 1);
  shader.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientOpenGL, 100);
  shader.setEnvClient(glslang::EShClientOpenGL, glslang::EShTargetOpenGL_450);

  glslang::TShader::ForbidIncluder includer;
  std::string preprocessed;
  if (shader.preprocess(GetDefaultResources(), 100, EEsProfile, false, false,
                        EShMsgOnlyPreprocessor, &preprocessed, includer)) {
    return preprocessed;
  }
  return source;
}

// Evaluates simple constant integer expressions inside GLSL array brackets, e.g. `4`, `2 + 1`, `2u * 3`.
struct ConstIntParser {
  std::string_view s;
  size_t pos = 0;
  bool ok = true;

  void skipWs() {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
  }
  int64_t parseExpr() {
    int64_t v = parseTerm();
    for (;;) {
      skipWs();
      if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
        char op = s[pos++];
        int64_t r = parseTerm();
        v = (op == '+') ? (v + r) : (v - r);
      } else {
        break;
      }
    }
    return v;
  }
  int64_t parseTerm() {
    int64_t v = parseUnary();
    for (;;) {
      skipWs();
      if (pos < s.size() && (s[pos] == '*' || s[pos] == '/')) {
        char op = s[pos++];
        int64_t r = parseUnary();
        if (op == '*') v *= r;
        else if (r != 0) v /= r;
        else ok = false;
      } else {
        break;
      }
    }
    return v;
  }
  int64_t parseUnary() {
    skipWs();
    if (pos < s.size() && s[pos] == '+') { ++pos; return parseUnary(); }
    if (pos < s.size() && s[pos] == '-') { ++pos; return -parseUnary(); }
    if (pos < s.size() && s[pos] == '(') {
      ++pos;
      int64_t v = parseExpr();
      skipWs();
      if (pos < s.size() && s[pos] == ')') ++pos;
      else ok = false;
      return v;
    }
    skipWs();
    if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) {
      ok = false;
      return 0;
    }
    size_t start = pos;
    if (s[pos] == '0' && pos + 1 < s.size() && (s[pos + 1] == 'x' || s[pos + 1] == 'X')) {
      pos += 2;
      while (pos < s.size() && std::isxdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    } else {
      while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    }
    std::string tok(s.substr(start, pos - start));
    if (pos < s.size() && (s[pos] == 'u' || s[pos] == 'U')) ++pos;
    char *end = nullptr;
    long long val = std::strtoll(tok.c_str(), &end, 0);
    if (!end || *end != '\0') ok = false;
    return static_cast<int64_t>(val);
  }
};

uint32_t evalArrayDim(std::string_view expr) {
  ConstIntParser p{expr, 0, true};
  const int64_t v = p.parseExpr();
  p.skipWs();
  if (!p.ok || p.pos != expr.size() || v <= 0 || v > 1024) return 1;
  return static_cast<uint32_t>(v);
}

uint32_t multiplyBracketDims(std::string_view text) {
  uint32_t mult = 1;
  size_t pos = 0;
  while ((pos = text.find('[', pos)) != std::string_view::npos) {
    const size_t end = text.find(']', pos + 1);
    if (end == std::string_view::npos) break;
    const uint32_t dim = evalArrayDim(text.substr(pos + 1, end - pos - 1));
    mult = std::min<uint32_t>(1024u, mult * dim);
    pos = end + 1;
  }
  return mult;
}

bool isStorageOrQualToken(std::string_view tok) {
  static constexpr std::string_view kQuals[] = {
      "in", "out", "inout", "attribute", "varying", "flat", "smooth", "noperspective",
      "centroid", "sample", "patch", "invariant", "precise", "lowp", "mediump", "highp",
      "const", "coherent", "volatile", "restrict", "readonly", "writeonly", "uniform", "buffer"};
  for (auto q : kQuals) {
    if (tok == q) return true;
  }
  return false;
}

uint32_t baseTypeLocationSlots(std::string_view typeName,
                               const std::unordered_map<std::string, uint32_t> &structSlots) {
  if (typeName == "mat2" || typeName == "mat2x2" || typeName == "mat2x3" || typeName == "mat2x4") return 2;
  if (typeName == "mat3" || typeName == "mat3x2" || typeName == "mat3x3" || typeName == "mat3x4") return 3;
  if (typeName == "mat4" || typeName == "mat4x2" || typeName == "mat4x3" || typeName == "mat4x4") return 4;
  if (typeName == "dvec3" || typeName == "dvec4") return 2;
  if (typeName == "dmat2" || typeName == "dmat2x2") return 2;
  if (typeName == "dmat2x3" || typeName == "dmat2x4") return 4;
  if (typeName == "dmat3" || typeName == "dmat3x2") return 3;
  if (typeName == "dmat3x3" || typeName == "dmat3x4") return 6;
  if (typeName == "dmat4" || typeName == "dmat4x2") return 4;
  if (typeName == "dmat4x3" || typeName == "dmat4x4") return 8;
  auto it = structSlots.find(std::string(typeName));
  if (it != structSlots.end()) return it->second;
  return 1;
}

// Removes leading/embedded `layout(...)` qualifiers from a declaration header.
std::string stripLayouts(std::string_view decl) {
  std::string out;
  out.reserve(decl.size());
  size_t i = 0;
  while (i < decl.size()) {
    if (decl.compare(i, 6, "layout") == 0 &&
        (i == 0 || !(std::isalnum(static_cast<unsigned char>(decl[i - 1])) || decl[i - 1] == '_'))) {
      size_t j = i + 6;
      while (j < decl.size() && std::isspace(static_cast<unsigned char>(decl[j]))) ++j;
      if (j < decl.size() && decl[j] == '(') {
        int depth = 1;
        ++j;
        while (j < decl.size() && depth > 0) {
          if (decl[j] == '(') ++depth;
          else if (decl[j] == ')') --depth;
          ++j;
        }
        i = j;
        out.push_back(' ');
        continue;
      }
    }
    out.push_back(decl[i++]);
  }
  return out;
}

uint32_t computeMemberListSlots(std::string_view body,
                                const std::unordered_map<std::string, uint32_t> &structSlots);

uint32_t computeDeclLocationSlots(std::string_view decl,
                                  const std::unordered_map<std::string, uint32_t> &structSlots) {
  const size_t brace = decl.find('{');
  if (brace != std::string_view::npos) {
    const size_t close = decl.rfind('}');
    if (close == std::string_view::npos || close <= brace) return 1;
    const uint32_t bodySlots = computeMemberListSlots(decl.substr(brace + 1, close - brace - 1), structSlots);
    const uint32_t tailMult = multiplyBracketDims(decl.substr(close + 1));
    return std::max(1u, bodySlots * tailMult);
  }
  const std::string clean = stripLayouts(decl);
  const uint32_t arrMult = multiplyBracketDims(clean);
  std::string typeName;
  for (size_t i = 0; i < clean.size();) {
    if (clean[i] == '[') {
      const size_t end = clean.find(']', i + 1);
      i = (end == std::string::npos) ? clean.size() : end + 1;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(clean[i])) || clean[i] == '_') {
      const size_t start = i;
      while (i < clean.size() && (std::isalnum(static_cast<unsigned char>(clean[i])) || clean[i] == '_')) ++i;
      const std::string_view tok(clean.data() + start, i - start);
      if (!isStorageOrQualToken(tok)) {
        typeName = std::string(tok);
        break;
      }
      continue;
    }
    ++i;
  }
  if (typeName.empty()) return 1;
  return std::max(1u, baseTypeLocationSlots(typeName, structSlots) * arrMult);
}

uint32_t computeMemberListSlots(std::string_view body,
                                const std::unordered_map<std::string, uint32_t> &structSlots) {
  uint32_t total = 0;
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t semi = body.find(';', pos);
    const std::string_view part = (semi == std::string_view::npos) ? body.substr(pos) : body.substr(pos, semi - pos);
    const std::string trimmed = trim(std::string(part));
    if (!trimmed.empty()) {
      // Handle comma-separated members inside structs like `vec2 a, b[2];`.
      size_t cpos = 0;
      std::vector<std::string> items;
      int paren = 0, brack = 0;
      for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == '(') ++paren;
        else if (trimmed[i] == ')' && paren) --paren;
        else if (trimmed[i] == '[') ++brack;
        else if (trimmed[i] == ']' && brack) --brack;
        else if (trimmed[i] == ',' && !paren && !brack) {
          items.push_back(trim(trimmed.substr(cpos, i - cpos)));
          cpos = i + 1;
        }
      }
      items.push_back(trim(trimmed.substr(cpos)));
      if (items.size() <= 1) {
        total += computeDeclLocationSlots(trimmed, structSlots);
      } else {
        // First item has type + declarator; subsequent items inherit the base type.
        const std::string firstClean = stripLayouts(items[0]);
        std::string typeTok;
        uint32_t typeArrMult = 1;
        size_t i = 0;
        while (i < firstClean.size()) {
          if (std::isalpha(static_cast<unsigned char>(firstClean[i])) || firstClean[i] == '_') {
            const size_t st = i;
            while (i < firstClean.size() && (std::isalnum(static_cast<unsigned char>(firstClean[i])) || firstClean[i] == '_')) ++i;
            const std::string_view tok(firstClean.data() + st, i - st);
            if (!isStorageOrQualToken(tok)) {
              typeTok = std::string(tok);
              while (i < firstClean.size() && std::isspace(static_cast<unsigned char>(firstClean[i]))) ++i;
              if (i < firstClean.size() && firstClean[i] == '[') {
                size_t end = firstClean.find(']', i + 1);
                if (end != std::string::npos) {
                  typeArrMult = evalArrayDim(std::string_view(firstClean).substr(i + 1, end - i - 1));
                }
              }
              break;
            }
            continue;
          }
          ++i;
        }
        const uint32_t base = baseTypeLocationSlots(typeTok, structSlots) * typeArrMult;
        total += computeDeclLocationSlots(items[0], structSlots);
        for (size_t k = 1; k < items.size(); ++k) {
          total += std::max(1u, base * multiplyBracketDims(items[k]));
        }
      }
    }
    if (semi == std::string_view::npos) break;
    pos = semi + 1;
  }
  return std::max(1u, total);
}

// Returns true if `decl` is an actual `in`/`out` variable or interface block declaration
// (as opposed to a bare qualifier like `layout(early_fragment_tests) in;`).
bool isInterfaceVariableDecl(std::string_view decl) {
  if (decl.find('{') != std::string_view::npos) return true;
  const std::string clean = stripLayouts(decl);
  unsigned nonQualIdents = 0;
  for (size_t i = 0; i < clean.size();) {
    if (clean[i] == '[') {
      const size_t end = clean.find(']', i + 1);
      i = (end == std::string::npos) ? clean.size() : end + 1;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(clean[i])) || clean[i] == '_') {
      const size_t start = i;
      while (i < clean.size() && (std::isalnum(static_cast<unsigned char>(clean[i])) || clean[i] == '_')) ++i;
      const std::string_view tok(clean.data() + start, i - start);
      if (!isStorageOrQualToken(tok)) ++nonQualIdents;
      continue;
    }
    ++i;
  }
  return nonQualIdents >= 2;
}

// Splits comma-separated non-block varying declarations like `out vec2 v_a, v_b[2];`
// so each variable receives its own non-overlapping `layout(location = ...)`.
std::vector<std::string> splitCommaVaryingDecl(const std::string &stmt) {
  if (stmt.find('{') != std::string::npos || stmt.find(',') == std::string::npos) return {stmt};
  const size_t semi = stmt.rfind(';');
  const std::string core = (semi == std::string::npos) ? stmt : stmt.substr(0, semi);
  std::vector<size_t> commas;
  int paren = 0, brack = 0;
  for (size_t i = 0; i < core.size(); ++i) {
    if (core[i] == '(') ++paren;
    else if (core[i] == ')' && paren) --paren;
    else if (core[i] == '[') ++brack;
    else if (core[i] == ']' && brack) --brack;
    else if (core[i] == ',' && !paren && !brack) commas.push_back(i);
  }
  if (commas.empty()) return {stmt};

  // Prefix is everything up to the first declarator name.
  const std::string firstPart = trim(core.substr(0, commas[0]));
  // Find the declarator identifier (last identifier before any `[` or `=` at the tail of firstPart).
  size_t nameEnd = firstPart.size();
  while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(firstPart[nameEnd - 1]))) --nameEnd;
  while (nameEnd > 0 && firstPart[nameEnd - 1] == ']') {
    const size_t lb = firstPart.rfind('[', nameEnd - 1);
    if (lb == std::string::npos) break;
    nameEnd = lb;
    while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(firstPart[nameEnd - 1]))) --nameEnd;
  }
  size_t nameStart = nameEnd;
  while (nameStart > 0 &&
         (std::isalnum(static_cast<unsigned char>(firstPart[nameStart - 1])) || firstPart[nameStart - 1] == '_')) {
    --nameStart;
  }
  if (nameStart == 0 || nameStart == nameEnd) return {stmt};
  const std::string prefix = trim(firstPart.substr(0, nameStart));

  std::vector<std::string> result;
  result.push_back(firstPart + ";");
  for (size_t i = 0; i < commas.size(); ++i) {
    const size_t start = commas[i] + 1;
    const size_t end = (i + 1 < commas.size()) ? commas[i + 1] : core.size();
    const std::string decl = trim(core.substr(start, end - start));
    if (!decl.empty()) result.push_back(prefix + " " + decl + ";");
  }
  return result;
}

// Renames ONLY the vertex entry point `void main()` / `void main(void)` (definition or prototype),
// leaving identifiers containing `main` (e.g. `u_mainTex`, `mainColor`, `domain`) and struct fields untouched.
bool renameVertexMainEntry(std::string &stmt) {
  const size_t brace = stmt.find('{');
  const std::string_view header(stmt.data(), brace == std::string::npos ? stmt.size() : brace);
  struct Tok { std::string_view text; size_t pos; };
  std::vector<Tok> toks;
  for (size_t i = 0; i < header.size();) {
    if (std::isspace(static_cast<unsigned char>(header[i]))) { ++i; continue; }
    if (std::isalpha(static_cast<unsigned char>(header[i])) || header[i] == '_') {
      const size_t st = i;
      while (i < header.size() && (std::isalnum(static_cast<unsigned char>(header[i])) || header[i] == '_')) ++i;
      toks.push_back({header.substr(st, i - st), st});
      continue;
    }
    toks.push_back({header.substr(i, 1), i});
    ++i;
  }
  if (toks.size() < 4) return false;
  if (toks[0].text != "void" || toks[1].text != "main" || toks[2].text != "(") return false;
  size_t next = 3;
  if (next < toks.size() && toks[next].text == "void") ++next;
  if (next >= toks.size() || toks[next].text != ")") return false;
  ++next;
  if (next < toks.size() && toks[next].text == ";") ++next;
  if (next != toks.size()) return false;
  stmt.replace(toks[1].pos, 4, "wyvernMain");
  return true;
}

bool extractStructDefinition(const std::string &stmt, std::string &nameOut, std::string_view &bodyOut) {
  const size_t brace = stmt.find('{');
  if (brace == std::string::npos) return false;
  const std::string header = trim(stmt.substr(0, brace));
  if (header.rfind("struct", 0) != 0 ||
      (header.size() > 6 && (std::isalnum(static_cast<unsigned char>(header[6])) || header[6] == '_'))) {
    return false;
  }
  const std::string name = trim(header.substr(6));
  if (name.empty()) return false;
  for (char c : name) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
  }
  const size_t close = stmt.rfind('}');
  if (close == std::string::npos || close <= brace) return false;
  nameOut = name;
  bodyOut = std::string_view(stmt).substr(brace + 1, close - brace - 1);
  return true;
}

}  // namespace

// The GLES compiler accepts multiple declarations per line and split block
// headers. Only split at global statement boundaries, never inside functions.
static std::vector<std::string> statements(const std::string &source) {
  std::vector<std::string> parts;
  std::string part;
  auto flush = [&] {
    auto s = trim(part);
    if (!s.empty()) parts.push_back(std::move(s));
    part.clear();
  };
  unsigned depth = 0;
  for (size_t i = 0; i < source.size(); ++i) {
    char ch = source[i];
    if (ch == '/' && source[i + 1] == '/') {
      i = source.find('\n', i);
      if (i == std::string::npos) break;
      ch = '\n';
    } else if (ch == '/' && source[i + 1] == '*') {
      auto end = source.find("*/", i + 2);
      if (end == std::string::npos) { part += source.substr(i); break; }
      i = end + 1;
      ch = ' ';
    }
    if (ch == '#' && !depth) {
      flush();
      const auto end = source.find('\n', i);
      auto directive = trim(source.substr(i, end - i));
      if (directive.find("version") == std::string::npos &&
          directive.find("extension") == std::string::npos &&
          directive.find("line") == std::string::npos)
        parts.push_back(directive);
      if (end == std::string::npos) break;
      i = end;
      continue;
    }
    if (!depth && std::isspace(static_cast<unsigned char>(ch))) {
      if (!part.empty() && part.back() != ' ') part += ' ';
      continue;
    }
    part += ch;
    if (ch == '{') ++depth;
    if (ch == '}' && depth && !--depth) {
      const auto brace = part.find('{');
      const auto cleanHeader = stripLayouts(std::string_view(part).substr(0, brace));
      if (cleanHeader.find('(') != std::string::npos) flush();
    }
    if (!depth && ch == ';') flush();
  }
  flush();
  return parts;
}

static std::atomic<int> g_relaxedPrecision{-1};  // -1 = read env on first use

bool relaxedPrecisionEnabled() {
  int v = g_relaxedPrecision.load();
  if (v < 0) {
    const char *e = std::getenv("WYVERN_RELAXED_PRECISION");
    v = (e && e[0] == '0') ? 0 : 1;  // default ON; WYVERN_RELAXED_PRECISION=0 restores all-fp32
    g_relaxedPrecision.store(v);
  }
  return v != 0;
}

void setRelaxedPrecisionEnabled(bool on) { g_relaxedPrecision.store(on ? 1 : 0); }

static std::string rewriteImpl(const std::string &source, ShaderStage stage,
                               const std::vector<BgfxUniformDecl> &uniforms, bool relaxed) {
  const bool fragment = stage == ShaderStage::Fragment;
  const auto base = samplerBaseForStage(stage);
  std::unordered_map<std::string, uint32_t> slots;
  std::set<uint32_t> usedBindings;
  for (const auto &u : uniforms) {
    // GLES uses 0xffff for uniforms whose location is assigned by the GL linker.
    if (u.isSampler() && u.regIndex < 64 && usedBindings.insert(base + u.regIndex).second)
      slots[u.name] = base + u.regIndex;
  }

  const std::string preprocessed = preprocessGlslEsIfNeeded(source, stage);
  auto rawParts = statements(preprocessed);
  std::unordered_map<std::string, uint32_t> structSlots;
  std::vector<std::string> parts;
  parts.reserve(rawParts.size());
  for (auto &s : rawParts) {
    if (s.rfind("precision ", 0) == 0) continue;
    const auto brace = s.find('{');
    const auto header = s.substr(0, brace);
    if (header.find('(') == std::string::npos || header.rfind("layout", 0) == 0) {
      replaceWord(s, "attribute", "in");
      replaceWord(s, "varying", stage == ShaderStage::Vertex ? "out" : "in");
      const auto updatedHeader = s.substr(0, s.find('{'));
      std::string sname;
      std::string_view sbody;
      if (extractStructDefinition(s, sname, sbody)) {
        structSlots[sname] = computeMemberListSlots(sbody, structSlots);
      }
      if (stage != ShaderStage::Compute && brace == std::string::npos &&
          !containsWord(updatedHeader, "uniform") && !containsWord(updatedHeader, "buffer") &&
          !containsWord(updatedHeader, "location") &&
          (containsWord(updatedHeader, "in") || containsWord(updatedHeader, "out")) &&
          isInterfaceVariableDecl(s)) {
        for (auto &piece : splitCommaVaryingDecl(s)) {
          parts.push_back(std::move(piece));
        }
        continue;
      }
    }
    parts.push_back(std::move(s));
  }

  std::set<uint32_t> inLocations, outLocations;
  static const std::regex location(R"(\blocation\s*=\s*(\d+))");
  static const std::regex binding(R"(\bbinding\s*=\s*(\d+))");
  for (const auto &s : parts) {
    if (s.rfind("layout", 0) != 0) continue;
    std::smatch m;
    if (std::regex_search(s, m, location) && !containsWord(s, "uniform")) {
      const uint32_t baseLoc = static_cast<uint32_t>(std::strtoul(m[1].str().c_str(), nullptr, 10));
      const uint32_t slots = computeDeclLocationSlots(s, structSlots);
      auto &used = containsWord(s, "out") ? outLocations : inLocations;
      for (uint32_t k = 0; k < slots; ++k) used.insert(baseLoc + k);
    }
    if (std::regex_search(s, m, binding))
      usedBindings.insert(std::strtoul(m[1].str().c_str(), nullptr, 10));
  }
  auto allocate = [](std::set<uint32_t> &used, uint32_t first) {
    while (!used.insert(first).second) ++first;
    return first;
  };
  auto allocateRange = [](std::set<uint32_t> &used, uint32_t first, uint32_t count) {
    if (count == 0) count = 1;
    for (;;) {
      bool ok = true;
      for (uint32_t k = 0; k < count; ++k) {
        if (used.count(first + k)) {
          ok = false;
          first += k + 1;
          break;
        }
      }
      if (ok) {
        for (uint32_t k = 0; k < count; ++k) used.insert(first + k);
        return first;
      }
    }
  };

  std::string members, body;
  std::vector<std::pair<std::string, std::string>> structDefs;
  for (auto &s : parts) {
    if (!relaxed && s.rfind("precision ", 0) == 0) continue;
    const auto brace = s.find('{');
    const auto header = s.substr(0, brace);
    if (header.find('(') != std::string::npos && header.rfind("layout", 0) != 0) {
      if (stage == ShaderStage::Vertex) {
        renameVertexMainEntry(s);
      }
      body += s + '\n';
      continue;
    }
    if (containsWord(header, "uniform")) {
      if (brace == std::string::npos && !isOpaqueTypeToken(s)) {
        members += "    " + trim(s.substr(s.find("uniform") + 7)) + "\n";
        continue;
      }
      const bool block = brace != std::string::npos;
      // ES image locations are GL uniform locations, not Vulkan I/O.
      if (!block && containsWord(header, "location")) {
        static const std::regex imageLocation(R"(\blocation\s*=\s*\d+\s*,\s*|,\s*location\s*=\s*\d+)");
        s = std::regex_replace(s, imageLocation, "");
      }
      std::string layout;
      if (block && !containsWord(header, "std140")) layout = "std140, ";
      if (!containsWord(header, "set")) layout += "set = 0, ";
      if (!containsWord(header, "binding")) {
        auto it = slots.find(extractDeclaredName(s));
        unsigned slot = it == slots.end() ? allocate(usedBindings, block ? uniformBindingForStage(stage) + 1 : base)
                                          : it->second;
        layout += "binding = " + std::to_string(slot) + ", ";
      }
      if (!layout.empty()) s = "layout(" + layout.substr(0, layout.size() - 2) + ") " + s;
    } else if (containsWord(header, "buffer")) {
      if (!containsWord(header, "set")) s = "layout(set = 0) " + s;
    } else if (stage != ShaderStage::Compute && !containsWord(header, "location") &&
               (containsWord(header, "in") || containsWord(header, "out")) &&
               isInterfaceVariableDecl(s)) {
      auto &used = containsWord(header, "in") ? inLocations : outLocations;
      const uint32_t slotCount = computeDeclLocationSlots(s, structSlots);
      s = "layout(location = " + std::to_string(allocateRange(used, 0, slotCount)) + ") " + s;
    } else {
      std::string sname;
      std::string_view sbody;
      if (extractStructDefinition(s, sname, sbody)) {
        structDefs.emplace_back(std::move(sname), s);
      }
    }
    body += s + "\n";
  }

  // If any hoisted uniform uses a user-defined struct type, hoist those struct definitions
  // ahead of `bgfx_Uniforms` (removing their duplicate from `body`).
  std::string hoistedStructs;
  if (!members.empty() && !structDefs.empty()) {
    std::set<std::string> needed;
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &[sname, sdef] : structDefs) {
        if (needed.count(sname)) continue;
        bool ref = containsWord(members, sname);
        if (!ref) {
          for (const auto &[oname, odef] : structDefs) {
            if (needed.count(oname) && containsWord(odef, sname)) {
              ref = true;
              break;
            }
          }
        }
        if (ref) {
          needed.insert(sname);
          changed = true;
        }
      }
    }
    if (!needed.empty()) {
      for (const auto &[sname, sdef] : structDefs) {
        if (!needed.count(sname)) continue;
        hoistedStructs += sdef + "\n";
        const std::string needle = sdef + "\n";
        const size_t pos = body.find(needle);
        if (pos != std::string::npos) body.erase(pos, needle.size());
      }
    }
  }

  std::ostringstream out;
  out << "#version 450\n";
  if (!hoistedStructs.empty()) out << hoistedStructs;
  if (!members.empty())
    out << "layout(std140, set = 0, binding = " << uniformBindingForStage(stage)
        << ") uniform bgfx_Uniforms {\n" << members << "};\n";

  if (fragment) {
    std::set<unsigned> targets;
    if (containsWord(body, "gl_FragColor")) {
      targets.insert(0);
      replaceWord(body, "gl_FragColor", "bgfx_FragColor");
    }
    if (containsWord(body, "gl_FragData")) {
      static const std::regex mrt(R"(\bgl_FragData\s*\[\s*(\d+)[uU]?\s*\])");
      std::string result;
      size_t pos = 0;
      for (std::sregex_iterator i(body.begin(), body.end(), mrt), end; i != end; ++i) {
        const unsigned n = std::strtoul((*i)[1].str().c_str(), nullptr, 10);
        targets.insert(n);
        result.append(body, pos, i->position() - pos);
        result += n ? "bgfx_FragData" + std::to_string(n) : "bgfx_FragColor";
        pos = i->position() + i->length();
      }
      result.append(body, pos);
      body = std::move(result);
    }
    for (unsigned n : targets)
      out << "layout(location = " << n << ") out highp vec4 "
          << (n ? "bgfx_FragData" + std::to_string(n) : "bgfx_FragColor") << ";\n";
    replaceWord(body, "gl_FragDepthEXT", "gl_FragDepth");
    // A zero specialization height marks a bottom-left render target,
    // where the framebuffer Y coordinate is already the GL coordinate.
    // wyvernRotation encodes backbuffer pre-rotation (0=0, 1=90, 2=180, 3=270 CW).
    const bool usesFragCoord = containsWord(body, "gl_FragCoord");
    const bool usesDfdx = containsWord(body, "dFdx");
    const bool usesDfdy = containsWord(body, "dFdy");
    const bool usesDfdxFine = containsWord(body, "dFdxFine");
    const bool usesDfdyFine = containsWord(body, "dFdyFine");
    const bool usesDfdxCoarse = containsWord(body, "dFdxCoarse");
    const bool usesDfdyCoarse = containsWord(body, "dFdyCoarse");
    if (usesFragCoord || usesDfdx || usesDfdy || usesDfdxFine || usesDfdyFine || usesDfdxCoarse || usesDfdyCoarse) {
      out << "layout(constant_id = 0) const highp float wyvernHeight = 0.0;\n"
          << "layout(constant_id = 1) const highp float wyvernWidth = 0.0;\n"
          << "layout(constant_id = 2) const uint wyvernRotation = 0u;\n";
    }
    if (usesFragCoord) {
      out << "highp vec4 wyvernFragCoord() {\n"
          << "  if (wyvernRotation == 1u) return vec4(gl_FragCoord.y, gl_FragCoord.x, gl_FragCoord.zw);\n"
          << "  if (wyvernRotation == 2u) return vec4(wyvernWidth - gl_FragCoord.x, gl_FragCoord.y, gl_FragCoord.zw);\n"
          << "  if (wyvernRotation == 3u) return vec4(wyvernWidth - gl_FragCoord.y, wyvernHeight - gl_FragCoord.x, gl_FragCoord.zw);\n"
          << "  return vec4(gl_FragCoord.x, wyvernHeight > 0.0 ? wyvernHeight - gl_FragCoord.y : gl_FragCoord.y, gl_FragCoord.zw);\n"
          << "}\n";
      replaceWord(body, "gl_FragCoord", "wyvernFragCoord()");
    }
    auto emitDeriv = [&](const char *name, const char *dxOp, const char *dyOp, bool isY) {
      for (const char *t : {"float", "vec2", "vec3", "vec4"}) {
        out << "highp " << t << " " << name << "(highp " << t << " p) { ";
        if (!isY) {
          out << "if (wyvernRotation == 1u) return " << dyOp << "(p); "
              << "if (wyvernRotation == 2u) return -" << dxOp << "(p); "
              << "if (wyvernRotation == 3u) return -" << dyOp << "(p); "
              << "return " << dxOp << "(p); }\n";
        } else {
          out << "if (wyvernRotation == 1u) return " << dxOp << "(p); "
              << "if (wyvernRotation == 2u) return " << dyOp << "(p); "
              << "if (wyvernRotation == 3u) return -" << dxOp << "(p); "
              << "return wyvernHeight > 0.0 ? -" << dyOp << "(p) : " << dyOp << "(p); }\n";
        }
      }
    };
    if (usesDfdx) { emitDeriv("wyvernDFdx", "dFdx", "dFdy", false); replaceWord(body, "dFdx", "wyvernDFdx"); }
    if (usesDfdy) { emitDeriv("wyvernDFdy", "dFdx", "dFdy", true); replaceWord(body, "dFdy", "wyvernDFdy"); }
    if (usesDfdxFine) { emitDeriv("wyvernDFdxFine", "dFdxFine", "dFdyFine", false); replaceWord(body, "dFdxFine", "wyvernDFdxFine"); }
    if (usesDfdyFine) { emitDeriv("wyvernDFdyFine", "dFdxFine", "dFdyFine", true); replaceWord(body, "dFdyFine", "wyvernDFdyFine"); }
    if (usesDfdxCoarse) { emitDeriv("wyvernDFdxCoarse", "dFdxCoarse", "dFdyCoarse", false); replaceWord(body, "dFdxCoarse", "wyvernDFdxCoarse"); }
    if (usesDfdyCoarse) { emitDeriv("wyvernDFdyCoarse", "dFdxCoarse", "dFdyCoarse", true); replaceWord(body, "dFdyCoarse", "wyvernDFdyCoarse"); }
  }
  if (body.find("texture") != std::string::npos) {
    for (auto dim : {"2D", "3D", "Cube", "2DArray"}) {
      for (auto suffix : {"", "Lod", "Grad", "Proj", "ProjLod", "ProjGrad"}) {
        std::string old = std::string("texture") + dim + suffix;
        replaceWord(body, old, std::string("texture") + suffix);
        replaceWord(body, old + "EXT", std::string("texture") + suffix);
      }
    }
  }
  replaceWord(body, "shadow2DEXT", "texture");
  replaceWord(body, "shadow2DProjEXT", "textureProj");
  if (containsWord(body, "shadow2D")) out << "#define shadow2D(s,p) vec4(texture(s,p))\n";
  if (containsWord(body, "shadow2DProj")) out << "#define shadow2DProj(s,p) vec4(textureProj(s,p))\n";
  if (stage == ShaderStage::Vertex) {
    replaceWord(body, "gl_VertexID", "gl_VertexIndex");
    replaceWord(body, "gl_InstanceID", "gl_InstanceIndex");
    out << "layout(constant_id = 0) const uint wyvernRotation = 0u;\n";
    body += "\nvoid main() {\n"
            "  wyvernMain();\n"
            "  if (wyvernRotation == 1u) gl_Position.xy = vec2(gl_Position.y, -gl_Position.x);\n"
            "  else if (wyvernRotation == 2u) gl_Position.xy = -gl_Position.xy;\n"
            "  else if (wyvernRotation == 3u) gl_Position.xy = vec2(-gl_Position.y, gl_Position.x);\n"
            "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n"
            "}\n";
  }
  out << body;
  return out.str();
}

std::string rewriteGlslEsForVulkan(const std::string &source,
                                   ShaderStage stage,
                                   const std::vector<BgfxUniformDecl> &uniforms) {
  return rewriteImpl(source, stage, uniforms, relaxedPrecisionEnabled());
}

static bool compileOnce(const std::string &glsl, ShaderStage stage, EShLanguage lang, std::vector<uint32_t> &outSpirv,
                        std::string &errorOut);

bool compileGlslEsToSpirv(const std::string &glslSource,
                          ShaderStage stage,
                          const std::vector<BgfxUniformDecl> &uniforms,
                          std::vector<uint32_t> &outSpirv,
                          std::string &outRewrittenGlsl,
                          std::string &errorOut) {
  outSpirv.clear();
  outRewrittenGlsl.clear();

  const EShLanguage lang = toGlslangStage(stage);
  if (lang == EShLangCount) {
    errorOut = "invalid shader stage";
    return false;
  }

  ensureGlslangInitialized();

  const bool relaxed = relaxedPrecisionEnabled();
  outRewrittenGlsl = rewriteImpl(glslSource, stage, uniforms, relaxed);
  if (compileOnce(outRewrittenGlsl, stage, lang, outSpirv, errorOut)) return true;
  if (!relaxed) return false;
  // Safety net: a shader that only fails with precision kept compiles as plain fp32.
  outRewrittenGlsl = rewriteImpl(glslSource, stage, uniforms, false);
  return compileOnce(outRewrittenGlsl, stage, lang, outSpirv, errorOut);
}

static bool compileOnce(const std::string &glsl, ShaderStage stage, EShLanguage lang, std::vector<uint32_t> &outSpirv,
                        std::string &errorOut) {
  outSpirv.clear();
  const char *strings[1] = {glsl.c_str()};
  const int lengths[1] = {static_cast<int>(glsl.size())};

  glslang::TShader shader(lang);
  shader.setStringsWithLengths(strings, lengths, 1);
  shader.setEntryPoint("main");
  shader.setSourceEntryPoint("main");
  shader.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 450);
  shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
  shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
  const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
  if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, messages)) {
    errorOut = std::string("glslang parse failed (") + shaderStageName(stage) + "): " + shader.getInfoLog();
    return false;
  }

  glslang::TProgram program;
  program.addShader(&shader);
  if (!program.link(messages)) {
    errorOut = std::string("glslang link failed (") + shaderStageName(stage) + "): " + program.getInfoLog();
    return false;
  }

  glslang::TIntermediate *intermediate = program.getIntermediate(lang);
  if (!intermediate) {
    errorOut = "glslang produced no intermediate representation";
    return false;
  }

  glslang::SpvOptions spvOptions{};
  spvOptions.validate = true;
  spv::SpvBuildLogger logger;
  glslang::GlslangToSpv(*intermediate, outSpirv, &logger, &spvOptions);

  if (outSpirv.size() < 5 || outSpirv[0] != kSpirvMagic) {
    errorOut = "glslang produced invalid SPIR-V output: " + logger.getAllMessages();
    outSpirv.clear();
    return false;
  }

  return true;
}

bool compileBgfxShaderBlob(const uint8_t *blobData,
                           size_t blobSize,
                           ShaderDiskCache *cache,
                           CompiledShader &out,
                           std::string &errorOut) {
  out = CompiledShader{};

  BgfxShaderBlob parsed{};
  if (!parseBgfxShaderBlob(blobData, blobSize, parsed, errorOut)) {
    return false;
  }

  out.stage = parsed.stage;
  // The precision switch changes the SPIR-V, so it is part of the cache key.
  out.blobHash = hashBytes64(blobData, blobSize);
  if (relaxedPrecisionEnabled()) out.blobHash ^= 0x5250ULL;
  out.uniformBinding = uniformBindingForStage(parsed.stage);
  out.uniforms = std::move(parsed.uniforms);
  out.attrIds = std::move(parsed.attrIds);
  out.uniformBufferSize = parsed.uniformBufferSize;

  if (parsed.payloadIsSpirv) {
    out.spirv.resize(parsed.code.size() / sizeof(uint32_t));
    std::memcpy(out.spirv.data(), parsed.code.data(), parsed.code.size());
    out.wasPrecompiledSpirv = true;
    return true;
  }

  const std::string glsl(reinterpret_cast<const char *>(parsed.code.data()), parsed.code.size());
  out.usesFragCoord = parsed.stage == ShaderStage::Fragment && containsWord(glsl, "gl_FragCoord");
  out.usesDerivatives = parsed.stage == ShaderStage::Fragment &&
                        (containsWord(glsl, "dFdx") || containsWord(glsl, "dFdy") ||
                         containsWord(glsl, "dFdxFine") || containsWord(glsl, "dFdyFine") ||
                         containsWord(glsl, "dFdxCoarse") || containsWord(glsl, "dFdyCoarse"));
  if (cache && cache->isEnabled()) {
    std::vector<uint32_t> cached;
    if (cache->lookup(out.blobHash, cached)) {
      out.spirv = std::move(cached);
      out.fromCache = true;
      return true;
    }
  }

  if (!compileGlslEsToSpirv(glsl, parsed.stage, out.uniforms, out.spirv, out.rewrittenGlsl, errorOut)) {
    return false;
  }

  if (cache && cache->isEnabled()) {
    cache->store(out.blobHash, out.spirv);
  }
  return true;
}

}  // namespace wyvern::vk
