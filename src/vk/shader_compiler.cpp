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
      if (directive.find("version") == std::string::npos && directive.find("extension") == std::string::npos)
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
    if (ch == '}' && depth && !--depth) flush();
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

  auto parts = statements(source);
  std::set<uint32_t> inLocations, outLocations;
  static const std::regex location(R"(\blocation\s*=\s*(\d+))");
  static const std::regex binding(R"(\bbinding\s*=\s*(\d+))");
  for (const auto &s : parts) {
    if (s.rfind("layout", 0) != 0) continue;
    std::smatch m;
    if (std::regex_search(s, m, location) && !containsWord(s, "uniform"))
      (containsWord(s, "out") ? outLocations : inLocations).insert(std::strtoul(m[1].str().c_str(), nullptr, 10));
    if (std::regex_search(s, m, binding))
      usedBindings.insert(std::strtoul(m[1].str().c_str(), nullptr, 10));
  }
  auto allocate = [](std::set<uint32_t> &used, uint32_t first) {
    while (!used.insert(first).second) ++first;
    return first;
  };

  std::string members, body;
  for (auto &s : parts) {
    if (!relaxed && s.rfind("precision ", 0) == 0) continue;
    const auto brace = s.find('{');
    const auto header = s.substr(0, brace);
    if (header.find('(') != std::string::npos && header.rfind("layout", 0) != 0) {
      body += s + '\n';
      continue;
    }
    replaceWord(s, "attribute", "in");
    replaceWord(s, "varying", stage == ShaderStage::Vertex ? "out" : "in");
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
               (containsWord(s, "in") || containsWord(s, "out"))) {
      auto &used = containsWord(s, "in") ? inLocations : outLocations;
      s = "layout(location = " + std::to_string(allocate(used, 0)) + ") " + s;
    }
    body += s + "\n";
  }

  std::ostringstream out;
  out << "#version 450\n";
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
    replaceWord(body, "main", "wyvernMain");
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
