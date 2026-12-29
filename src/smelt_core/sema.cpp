#include "sema.hpp"
#include "ast.hpp"
#include "diagnostics.hpp"
#include "git.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
namespace smelt {
namespace {
auto oneOf(std::string_view s, std::initializer_list<std::string_view> options)
    -> bool {
  return std::find(options.begin(), options.end(), s) != options.end();
}

auto oneOfInt(std::int64_t v, std::initializer_list<int> options) -> bool {
  return std::find(options.begin(), options.end(), v) != options.end();
}

auto escapesProject(const std::string &path) -> bool {
  return (!path.empty() && path.front() == '/') ||
         path.find("..") != std::string::npos;
}

auto validName(const std::string &s) -> bool {
  if (s.empty())
    return false;
  return std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

auto dependencySourceError(const DependencyInfo &info) -> std::string {
  const std::string who = "dependency '" + info.name + "'";
  const int sources = int(!info.path.empty()) + int(info.git.has_value()) +
                      int(info.registry.has_value()) +
                      int(!info.pkgConfig.empty()) +
                      int(info.cmake.has_value());

  if (sources != 1)
    return who + " needs exactly one of 'path', 'git', 'registry', 'find', or "
                 "'cmake'";

  if (!info.cmakeOptions.empty() && !info.registry)
    return who + ": 'cmake_options' only applies to registry packages";

  if (info.cmake) {
    if (info.cmake->empty())
      return who + ": 'cmake' path must not be empty";
    if (info.tag || info.commit || info.version)
      return who +
             ": 'cmake' cannot be combined with 'tag', 'commit', or 'version'";
    return {};
  }

  if (!info.pkgConfig.empty()) {
    if (info.tag || info.commit || info.version)
      return who +
             ": 'find' cannot be combined with 'tag', 'commit', or 'version'";
    return {};
  }

  if (info.registry) {
    if (!validName(*info.registry))
      return who + ": 'registry' name is not valid";
    if (!info.version)
      return who + " needs a 'version' with 'registry'";
    if (info.tag || info.commit)
      return who + ": 'tag' and 'commit' are not allowed with 'registry'";
    const std::string &v = *info.version;
    if (v.empty() || v[0] == '.' || v.find('/') != std::string::npos)
      return who + ": 'version' must be a single directory name";
    return {};
  }

  if (info.version)
    return who + ": 'version' needs 'registry'";

  if (!info.path.empty()) {
    if (info.tag || info.commit)
      return who + ": 'tag' and 'commit' need 'git'";
    return {};
  }

  if (info.tag.has_value() == info.commit.has_value())
    return who + " needs exactly one of 'tag' or 'commit'";
  if (info.commit && !isFullCommitHash(*info.commit))
    return who + ": 'commit must be a full 40-character hash";
  if (!isAllowedGitUrl(*info.git))
    return who + ": 'git' must be an https:// URL";
  return {};
}

class Checker {
public:
  explicit Checker(Diagnostics &diags) : diags_(diags) {}

  auto run(const ProjectFile &file) -> std::optional<Model> {
    Model m;

    if (file.projects.size() > 1)
      error(file.projects[1].loc, "only one 'project' declaration is allowed");

    m.project = checkProject(file.projects.front());
    m.profiles = checkProfiles(file.profiles);
    m.dependencies = checkDependencyDecls(file.dependencies);
    m.targets = checkTargets(file.targets);
    checkDependencies(m.targets, m.dependencies);
    if (m.project.build && !m.targets.empty())
      error(m.project.loc, "build = \"cmake\" cannot be combined with targets");

    if (diags_.hasErrors())
      return std::nullopt;
    return m;
  }

private:
  Diagnostics &diags_;

  void error(SourceLoc loc, std::string message) {
    diags_.error(loc, std::move(message));
  }

  auto asString(const Assign &a) -> std::optional<std::string> {
    if (a.value.kind == Value::Kind::String)
      return a.value.text;
    error(a.value.loc, "'" + a.key + "' must be a quoted string");
    return std::nullopt;
  }

  auto asBool(const Assign &a) -> std::optional<bool> {
    if (a.value.kind == Value::Kind::Bool)
      return a.value.boolean;
    error(a.value.loc, "'" + a.key + "' must be true or false");
    return std::nullopt;
  }

  auto asWord(const Assign &a) -> std::optional<std::string> {
    if (a.value.kind == Value::Kind::Word)
      return a.value.text;
    error(a.value.loc, "'" + a.key + "' must be a bare word");
    return std::nullopt;
  }

  auto asInt(const Assign &a) -> std::optional<std::int64_t> {
    if (a.value.kind == Value::Kind::Integer)
      return a.value.integer;
    error(a.value.loc, "'" + a.key + "' must be an integer");
    return std::nullopt;
  }

  auto asStringList(const Assign &a)
      -> std::optional<std::vector<std::string>> {
    if (a.value.kind != Value::Kind::List) {
      error(a.value.loc, "'" + a.key + "' must be a list of quoted strings");
      return std::nullopt;
    }
    std::vector<std::string> out;
    for (const auto &item : a.value.items) {
      if (item.kind != Value::Kind::String) {
        error(item.loc, "items in '" + a.key + "' must be quoted strings");
        return std::nullopt;
      }
      out.push_back(item.text);
    }
    return out;
  }

  void assignList(const Assign &a, std::vector<std::string> &out) {
    if (auto list = asStringList(a))
      out = std::move(*list);
  }

  void checkDuplicates(const std::vector<Assign> &assigns) {
    std::set<std::string> seen;
    for (const auto &a : assigns) {
      if (!seen.insert(a.key).second)
        error(a.loc, "setting '" + a.key + "' is already set");
    }
  }

  void unknownKey(const Assign &a, std::string_view block) {
    if (a.key == "sources") {
      error(a.loc, "'sources' is not a valid setting; targets find their files "
                   "automatically, and 'files' filters them");
    } else {
      error(a.loc, "unknown setting '" + a.key + "' in " + std::string(block));
    }
  }

  auto checkProject(const ProjectDecl &decl) -> ProjectInfo {
    ProjectInfo p;
    p.loc = decl.loc;
    p.name = decl.name;

    if (p.name.empty())
      error(decl.loc, "project name must not be empty");

    checkDuplicates(decl.assigns);

    for (const auto &a : decl.assigns) {
      if (a.key == "version") {
        if (auto v = asString(a))
          p.version = *v;
      } else if (a.key == "cxx_std") {
        if (auto v = asInt(a)) {
          if (oneOfInt(*v, {11, 14, 17, 20, 23, 26}))
            p.cxxStd = static_cast<int>(*v);
          else
            error(a.value.loc, "cxx_std must be 11, 14, 17, 20, 23, or 26");
        }
      } else if (a.key == "c_std") {
        if (auto v = asInt(a)) {
          if (oneOfInt(*v, {89, 99, 11, 17, 23}))
            p.cStd = static_cast<int>(*v);
          else
            error(a.value.loc, "c_std must be 89, 99, 11, 17, or 23");
        }
      } else if (a.key == "std_module") {
        if (auto b = asBool(a))
          p.stdModule = *b;
      } else if (a.key == "build") {
        if (auto v = asString(a)) {
          if (*v == "cmake")
            p.build = *v;
          else
            error(a.value.loc, "build must be \"cmake\"");
        }
      } else if (a.key == "cmake_options") {
        if (auto v = asStringList(a)) {
          for (const auto &opt : *v) {
            if (opt.rfind("-D", 0) != 0)
              error(a.value.loc,
                    "cmake_options must start with -D, found '" + opt + "'");
          }
          p.cmakeOptions = std::move(*v);
        }
      } else {
        unknownKey(a, "project");
      }
    }

    if (p.stdModule && (!p.cxxStd || *p.cxxStd < 23))
      error(decl.loc, "std_module needs cxx_std = 23 or newer");
    if (!p.cmakeOptions.empty() && !p.build)
      error(decl.loc, "cmake_options needs build = \"cmake\"");

    return p;
  }

  auto checkProfiles(const std::vector<ProfileDecl> &decls)
      -> std::vector<ProfileInfo> {
    std::vector<ProfileInfo> out{
        {"debug", Optimization::None, true, {}},
        {"release", Optimization::Speed, false, {}},
    };
    std::set<std::string> seen;

    for (const auto &d : decls) {
      if (!seen.insert(d.name).second) {
        error(d.loc, "profile '" + d.name + "' is declared twice");
        continue;
      }

      auto it = std::find_if(out.begin(), out.end(), [&](const ProfileInfo &p) {
        return p.name == d.name;
      });
      if (it == out.end()) {
        error(d.loc, "profile name must be 'debug' or 'release', found '" +
                         d.name + "'");
        continue;
      }

      checkDuplicates(d.assigns);

      for (const auto &a : d.assigns) {
        if (a.key == "optimization") {
          if (auto w = asWord(a)) {
            if (*w == "none")
              it->optimization = Optimization::None;
            else if (*w == "speed")
              it->optimization = Optimization::Speed;
            else if (*w == "size")
              it->optimization = Optimization::Size;
            else
              error(a.value.loc, "optimization must be none, speed, or size");
          }
        } else if (a.key == "debug_info") {
          if (auto b = asBool(a))
            it->debugInfo = *b;
        } else if (a.key == "defines") {
          if (auto list = asStringList(a))
            it->defines = std::move(*list);
        } else {
          unknownKey(a, "profile");
        }
      }
    }
    return out;
  }

  auto checkTargets(const std::vector<TargetDecl> &decls)
      -> std::vector<TargetInfo> {
    std::vector<TargetInfo> out;
    std::set<std::string> seen;

    for (const auto &d : decls) {
      TargetInfo t = checkTarget(d);
      if (!seen.insert(t.name).second) {
        error(d.loc, "target '" + t.name + "' is declared twice");
        continue;
      }
      out.push_back(std::move(t));
    }
    return out;
  }

  auto checkTarget(const TargetDecl &d) -> TargetInfo {
    TargetInfo t;
    t.loc = d.loc;
    t.name = d.name;

    if (t.name.empty())
      error(d.loc, "target name must not be empty");
    else if (t.name.find('.') != std::string::npos)
      error(d.loc, "target name '" + t.name + "' must not contain '.'");

    checkDuplicates(d.assigns);

    bool hasType = false;
    std::optional<SourceLoc> exportLoc;

    for (const auto &a : d.assigns) {
      if (a.key == "type") {
        hasType = true;
        if (auto w = asWord(a)) {
          if (*w == "exe")
            t.type = TargetType::Exe;
          else if (*w == "static_lib")
            t.type = TargetType::StaticLib;
          else if (*w == "header_only")
            t.type = TargetType::HeaderOnly;
          else
            error(a.value.loc, "type must be exe static_lib, or header_only");
        }
      } else if (a.key == "source_dir") {
        if (auto s = asString(a)) {
          if (escapesProject(*s))
            error(a.value.loc,
                  "source_dir must be a relative path inside the project");
          else
            t.sourceDir = *s;
        }
      } else if (a.key == "export") {
        exportLoc = a.loc;
        if (auto b = asBool(a))
          t.exported = *b;
      } else if (a.key == "warnings") {
        if (auto w = asWord(a)) {
          if (*w == "all")
            t.warnings = WarningLevel::All;
          else if (*w == "default")
            t.warnings = WarningLevel::Default;
          else if (*w == "none")
            t.warnings = WarningLevel::None;
          else
            error(a.value.loc, "warnings must be all, default, or none");
        }
      } else if (a.key == "files") {
        assignList(a, t.files);
      } else if (a.key == "exclude") {
        assignList(a, t.exclude);
      } else if (a.key == "public_includes") {
        assignList(a, t.publicIncludes);
      } else if (a.key == "private_includes") {
        assignList(a, t.privateIncludes);
      } else if (a.key == "defines") {
        assignList(a, t.defines);
      } else if (a.key == "public_defines") {
        assignList(a, t.publicDefines);
      } else if (a.key == "compile_options") {
        assignList(a, t.compileOptions);
      } else if (a.key == "link") {
        assignList(a, t.link);
      } else if (a.key == "frameworks") {
        assignList(a, t.frameworks);
      } else if (a.key == "depends") {
        checkDepends(a, t);
      } else {
        unknownKey(a, "target");
      }
    }

    if (!hasType)
      error(d.loc, "target '" + t.name + "' has no 'type'");

    if (t.exported && t.type == TargetType::Exe && exportLoc)
      error(*exportLoc, "only static_lib targets can be exported");

    for (const auto &block : d.onBlocks)
      checkPlatformBlock(block, t);

    return t;
  }

  void checkDepends(const Assign &a, TargetInfo &t) {
    if (a.value.kind != Value::Kind::List) {
      error(a.value.loc, "'depends' must be a list of quoted strings");
      return;
    }
    for (const auto &item : a.value.items) {
      if (item.kind != Value::Kind::String) {
        error(item.loc, "items in 'depends' must be quoted strings");
        continue;
      }
      t.depends.push_back({item.loc, item.text});
    }
  }

  auto checkDependencyDecls(const std::vector<DependencyDecl> &decls)
      -> std::vector<DependencyInfo> {
    std::vector<DependencyInfo> out;
    std::set<std::string> seen;

    for (const auto &d : decls) {
      if (!validName(d.name)) {
        error(d.loc, "dependency name '" + d.name +
                         "' must use only letters, digits, '_' and '-'");
        continue;
      }
      if (!seen.insert(d.name).second) {
        error(d.loc, "dependency '" + d.name + "' is declared twice");
        continue;
      }

      DependencyInfo info;
      info.loc = d.loc;
      info.name = d.name;
      checkDuplicates(d.assigns);

      for (const auto &a : d.assigns) {
        if (a.key == "path") {
          if (auto s = asString(a))
            info.path = *s;
        } else if (a.key == "git") {
          if (auto s = asString(a))
            info.git = *s;
        } else if (a.key == "tag") {
          if (auto s = asString(a))
            info.tag = *s;
        } else if (a.key == "commit") {
          if (auto s = asString(a))
            info.commit = *s;
        } else if (a.key == "registry") {
          if (auto s = asString(a))
            info.registry = *s;
        } else if (a.key == "version") {
          if (auto s = asString(a))
            info.version = *s;
        } else if (a.key == "target") {
          if (auto s = asString(a))
            info.target = *s;
        } else if (a.key == "cmake") {
          if (auto s = asString(a))
            info.cmake = *s;
        } else if (a.key == "cmake_options") {
          if (auto v = asStringList(a)) {
            for (const auto &opt : *v) {
              if (opt.rfind("-D", 0) != 0)
                error(a.value.loc,
                      "cmake_options must start with -D, found '" + opt + "'");
            }
            info.cmakeOptions = std::move(*v);
          }
        } else if (a.key == "find") {
          if (auto names = checkFind(a))
            info.pkgConfig = std::move(*names);
        } else {
          unknownKey(a, "dependency");
        }
      }

      if (auto msg = dependencySourceError(info); !msg.empty()) {
        error(d.loc, msg);
        continue;
      }
      out.push_back(std::move(info));
    }

    return out;
  }

  auto pkgConfigName(const Value &call) -> std::optional<std::string> {
    if (call.items.size() != 1 || call.items[0].kind != Value::Kind::String) {
      error(call.loc, "pkg_config() takes one quoted package name");
      return std::nullopt;
    }
    if (call.items[0].text.empty()) {
      error(call.loc, "pkg_config() package name must not be empty");
      return std::nullopt;
    }
    return call.items[0].text;
  }

  auto checkFind(const Assign &a) -> std::optional<std::vector<std::string>> {
    const Value &v = a.value;
    if (v.kind != Value::Kind::Call) {
      error(v.loc, "'find' must be pkg_config(...) or first(...)");
      return std::nullopt;
    }

    if (v.text == "pkg_config") {
      auto name = pkgConfigName(v);
      if (!name)
        return std::nullopt;
      return std::vector<std::string>{*name};
    }

    if (v.text != "first") {
      error(v.loc, "unknown provider '" + v.text + "' in 'find'");
      return std::nullopt;
    }
    if (v.items.empty()) {
      error(v.loc, "first() needs at least one provider");
      return std::nullopt;
    }

    std::vector<std::string> names;
    for (const auto &item : v.items) {
      if (item.kind != Value::Kind::Call || item.text != "pkg_config") {
        error(item.loc, "first() takes only pkg_config(...) providers");
        return std::nullopt;
      }
      auto name = pkgConfigName(item);
      if (!name)
        return std::nullopt;
      names.push_back(*name);
    }
    return names;
  }

  void checkPlatformBlock(const OnBlock &block, TargetInfo &t) {
    if (!oneOf(block.platform, {"linux", "macos", "windows"})) {
      error(block.loc, "unknown platform '" + block.platform + "'");
      return;
    }
    if (t.platforms.count(block.platform)) {
      error(block.loc,
            "platform '" + block.platform + "' is declared twice in target");
      return;
    }

    checkDuplicates(block.assigns);

    PlatformRules rules;
    for (const auto &a : block.assigns) {
      if (a.key == "files")
        assignList(a, rules.files);
      else if (a.key == "exclude")
        assignList(a, rules.exclude);
      else if (a.key == "link")
        assignList(a, rules.link);
      else if (a.key == "defines")
        assignList(a, rules.defines);
      else if (a.key == "frameworks")
        assignList(a, rules.frameworks);
      else
        error(a.loc, "setting '" + a.key + "' is not allowed in an 'on' block");
    }
    t.platforms[block.platform] = std::move(rules);
  }

  void checkDependencies(const std::vector<TargetInfo> &targets,
                         const std::vector<DependencyInfo> &deps) {
    std::map<std::string, const TargetInfo *> byName;
    for (const auto &t : targets)
      byName[t.name] = &t;

    std::set<std::string> depNames;
    for (const auto &d : deps)
      depNames.insert(d.name);

    for (const auto &t : targets) {
      if (depNames.count(t.name))
        error(t.loc, "'" + t.name + "' is both a target and a dependency");

      for (const auto &dep : t.depends) {
        const std::size_t dot = dep.name.find('.');
        if (dot == std::string::npos) {
          if (!byName.count(dep.name) && !depNames.count(dep.name))
            error(dep.loc, "unknown target '" + dep.name + "' in depends");
          continue;
        }
        const std::string alias = dep.name.substr(0, dot);
        const std::string rest = dep.name.substr(dot + 1);
        if (!depNames.count(alias))
          error(dep.loc, "unknown dependency '" + alias + "' in depends");
        else if (rest.empty() || rest.find('.') != std::string::npos)
          error(dep.loc, "'" + dep.name + "' is not a valid target reference");
      }
    }

    enum class Mark : std::uint8_t { None, Active, Done };
    std::map<std::string, Mark> marks;
    std::vector<std::string> stack;

    std::function<void(const TargetInfo &)> visit = [&](const TargetInfo &t) {
      marks[t.name] = Mark::Active;
      stack.push_back(t.name);

      for (const auto &dep : t.depends) {
        const auto it = byName.find(dep.name);
        if (it == byName.end())
          continue;

        const Mark m = marks[dep.name];
        if (m == Mark::Active) {
          std::string path;
          const auto start = std::find(stack.begin(), stack.end(), dep.name);
          for (auto p = start; p != stack.end(); ++p)
            path += *p + " -> ";
          path += dep.name;
          error(dep.loc, "dependency cycle: " + path);
        } else if (m == Mark::None) {
          visit(*it->second);
        }
      }

      stack.pop_back();
      marks[t.name] = Mark::Done;
    };

    for (const auto &t : targets) {
      if (marks[t.name] == Mark::None)
        visit(t);
    }
  }
};
} // namespace

auto analyze(const ProjectFile &file, Diagnostics &diags)
    -> std::optional<Model> {
  if (file.projects.empty())
    return std::nullopt;

  Checker checker(diags);
  return checker.run(file);
}

auto hostPlatform() -> std::string_view {
#if defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

} // namespace smelt
