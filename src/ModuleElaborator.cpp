#include "ModuleElaborator.h"

#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string_view>
#include <vector>
#include "PNode.h"

namespace {
[[noreturn]] void choiceError(PNode* node, const char* format, ...) {
  std::fprintf(stderr, "Error at line %d: ", node->lineno);
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::exit(EXIT_FAILURE);
}

std::optional<uint64_t> parseEncoding(std::string_view text, int width) {
  uint64_t value;
  const char* end = text.data() + text.size();
  auto result = std::from_chars(text.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || (width < 64 && value >= (uint64_t{1} << width)))
    return std::nullopt;
  return value;
}

bool containsChoice(PNode* type) {
  if (type->type == P_CHOICE_TYPE) return true;
  for (PNode* child : type->child) {
    if (containsChoice(child)) return true;
  }
  return false;
}

// Compare port trees, not source locations or annotations. Node kinds encode directions,
// flips and ground types; names include integer signedness, field names and choice domains.
bool sameInterface(PNode* lhs, PNode* rhs, PNode* arm) {
  if (lhs->isProbe || rhs->isProbe) choiceError(arm, "paraminstchoice candidates with probe ports are unsupported");
  if (lhs->type != rhs->type || std::strcmp(lhs->name, rhs->name) || lhs->width != rhs->width ||
      lhs->child.size() != rhs->child.size())
    return false;
  if (lhs->type == P_AG_ARRAY) {
    auto dimension = [](PNode* node) {
      std::string_view size(node->getExtra(0));
      while (size.size() > 1 && size.front() == '0') size.remove_prefix(1);
      return size;
    };
    if (dimension(lhs) != dimension(rhs)) return false;
  }
  for (size_t i = 0; i < lhs->child.size(); ++i) {
    if (!sameInterface(lhs->child[i], rhs->child[i], arm)) return false;
  }
  return true;
}
}  // namespace

ModuleElaborator::ModuleElaborator(PNode* circuit) {
  for (PNode* node : circuit->child) {
    if (node->type == P_CHOICE_DOMAIN) {
      addDomain(node);
    } else if (node->type == P_MOD || node->type == P_EXTMOD) {
      if (!modules.emplace(node->name, node).second) choiceError(node, "duplicate module definition '%s'", node->name);
      if (!std::strcmp(node->name, circuit->name)) top = node;
    }
  }
  if (!top || top->type != P_MOD) choiceError(circuit, "top module '%s' is not defined", circuit->name);

  // A module may instantiate a later definition. Collect all interfaces before checking bodies.
  for (PNode* node : circuit->child) {
    if (node->type == P_MOD || node->type == P_EXTMOD) collectPorts(node);
  }
  for (PNode* node : circuit->child) {
    if (node->type == P_MOD) analyzeModule(node);
  }
}

void ModuleElaborator::addDomain(PNode* node) {
  if (node->width < 1 || node->width > 64)
    choiceError(node, "choice domain '%s' width must be between 1 and 64, got %d", node->name, node->width);
  auto [it, inserted] = domains.emplace(node->name, Domain{node->width, {}});
  if (!inserted) choiceError(node, "duplicate choice domain '%s'", node->name);
  std::set<uint64_t> encodings;
  for (PNode* item : node->child) {
    auto value = parseEncoding(item->getExtra(0), node->width);
    if (!value)
      choiceError(item, "invalid or out-of-range encoding '%s' for choice case '%s.%s' (width %d)", item->getExtra(0),
                  node->name, item->name, node->width);
    if (!it->second.cases.emplace(item->name, *value).second)
      choiceError(item, "duplicate choice case '%s' in domain '%s'", item->name, node->name);
    if (!encodings.insert(*value).second)
      choiceError(item, "duplicate encoding %s in choice domain '%s'", item->getExtra(0), node->name);
  }
}

void ModuleElaborator::collectPorts(PNode* module) {
  auto& inputs = ports[module];
  std::set<std::string_view> names;
  for (PNode* port : module->getChild(0)->child) {
    if (!names.insert(port->name).second)
      choiceError(port, "duplicate port '%s' in module '%s'", port->name, module->name);
    PNode* type = port->getChild(0);
    if (type->type != P_CHOICE_TYPE) {
      if (containsChoice(type))
        choiceError(port, "choice type for port '%s.%s' must be a direct 'Choice of Domain'", module->name, port->name);
      continue;
    }
    if (port->type != P_INPUT) choiceError(port, "choice port '%s.%s' must be an input", module->name, port->name);
    if (!domains.count(type->name))
      choiceError(port, "choice port '%s.%s' references unknown domain '%s'", module->name, port->name, type->name);
    inputs.emplace(port->name, type->name);
  }
}

PNode* ModuleElaborator::lookupModule(PNode* node) const {
  auto it = modules.find(node->getExtra(0));
  if (it == modules.end()) choiceError(node, "module '%s' is not defined", node->getExtra(0));
  return it->second;
}

uint64_t ModuleElaborator::lookupCase(PNode* node, const std::string& domain) const {
  auto it = domains.find(domain);
  if (it == domains.end()) choiceError(node, "unknown choice domain '%s'", domain.c_str());
  auto item = it->second.cases.find(node->name);
  if (item == it->second.cases.end())
    choiceError(node, "unknown choice case '%s' in domain '%s'", node->name, domain.c_str());
  return item->second;
}

std::pair<std::string, ModuleElaborator::Expr> ModuleElaborator::parseExpr(PNode* node, const Ports& inputs) const {
  if (node->type == P_CHOICE_CONST) return {node->info, lookupCase(node, node->info)};
  if (node->type != P_REF || !node->child.empty())
    choiceError(node, "unsupported choice expression; expected a choice constant or formal choice input");
  auto input = inputs.find(node->name);
  if (input == inputs.end())
    choiceError(node, "'%s' is not a formal choice input of the containing module", node->name);
  return {input->second, input->first};
}

ModuleElaborator::Selection ModuleElaborator::parseSelection(PNode* node, PNode* target, const Ports& inputs) const {
  auto [domain, selector] = parseExpr(node->getChild(0), inputs);
  Selection choice{std::move(selector), {}};
  for (size_t i = 1; i < node->child.size(); ++i) {
    PNode* arm = node->child[i];
    PNode* alternative = lookupModule(arm);
    if (!choice.alternatives.emplace(lookupCase(arm, domain), alternative).second)
      choiceError(arm, "duplicate case '%s' in paraminstchoice '%s'", arm->name, node->name);
    if (!sameInterface(target->getChild(0), alternative->getChild(0), arm))
      choiceError(arm, "paraminstchoice candidates '%s' and '%s' have incompatible interfaces", target->name,
                  alternative->name);
  }
  return choice;
}

void ModuleElaborator::analyzeModule(PNode* module) {
  const auto& inputs = ports.at(module);
  std::map<std::string_view, PNode*> declarations;
  std::vector<PNode*> assignments;
  auto scan = [&](auto& self, PNode* node, bool direct) -> void {
    switch (node->type) {
      case P_INST:
      case P_PARAM_INST_CHOICE: {
        if (!declarations.emplace(node->name, node).second) choiceError(node, "duplicate instance '%s'", node->name);
        Instance& info = instances[node];
        info.target = lookupModule(node);
        if (node->type == P_PARAM_INST_CHOICE) info.choice = parseSelection(node, info.target, inputs);
        return;
      }
      case P_PROP_ASSIGN:
        if (!direct) choiceError(node, "conditional or nested propassign is not supported");
        assignments.push_back(node);
        return;
      case P_CHOICE_TYPE: choiceError(node, "choice types are only supported on module input ports");
      case P_REF:
        if (node->child.empty() && !inputs.empty() && inputs.count(node->name))
          choiceError(node, "choice input '%s' cannot be used as a hardware value", node->name);
        break;
      default: break;
    }
    for (PNode* child : node->child) self(self, child, false);
  };
  for (PNode* stmt : module->getChild(1)->child) scan(scan, stmt, true);

  // Assignments are declarative: the instance may appear later in the statement list.
  for (PNode* stmt : assignments) {
    PNode* dest = stmt->getChild(0);
    if (dest->type != P_REF || dest->child.size() != 1 || dest->getChild(0)->type != P_REF_DOT ||
        !dest->getChild(0)->child.empty())
      choiceError(stmt, "propassign destination must be <instance>.<choice-port>");
    auto decl = declarations.find(dest->name);
    if (decl == declarations.end()) choiceError(stmt, "propassign targets unknown instance '%s'", dest->name);
    Instance& info = instances.at(decl->second);
    const char* name = dest->getChild(0)->name;
    const auto& formals = ports.at(info.target);
    auto formal = formals.find(name);
    if (formal == formals.end()) choiceError(stmt, "propassign target '%s.%s' is not a choice input", dest->name, name);
    auto [domain, expr] = parseExpr(stmt->getChild(1), inputs);
    if (domain != formal->second)
      choiceError(stmt, "propassign domain mismatch for '%s.%s': got '%s', expected '%s'", dest->name, name,
                  domain.c_str(), formal->second.c_str());
    if (!info.bindings.emplace(name, std::move(expr)).second)
      choiceError(stmt, "multiple propassigns target '%s.%s'", dest->name, name);
  }
  for (const auto& [name, decl] : declarations) {
    const Instance& info = instances.at(decl);
    for (const auto& [port, domain] : ports.at(info.target)) {
      if (!info.bindings.count(port))
        choiceError(decl, "instance '%s' of module '%s' is missing propassign for choice port '%s'", decl->name,
                    info.target->name, port.c_str());
    }
  }
}

ModuleElaborator::ResolvedInstance ModuleElaborator::resolveTop(
    const std::map<std::string, std::string>& bindings) const {
  const auto& inputs = ports.at(top);
  for (const auto& [port, value] : bindings) {
    if (!inputs.count(port)) choiceError(top, "--elab-choice names unknown top-level choice port '%s'", port.c_str());
  }
  Env env;
  for (const auto& [port, domainName] : inputs) {
    auto binding = bindings.find(port);
    if (binding == bindings.end())
      choiceError(top, "top-level choice port '%s' of domain '%s' is unbound; pass --elab-choice=%s=<case-or-encoding>",
                  port.c_str(), domainName.c_str(), port.c_str());
    const Domain& domain = domains.at(domainName);
    const auto& text = binding->second;
    auto item = domain.cases.find(text);
    if (item != domain.cases.end()) {
      env.emplace(port, item->second);
    } else {
      auto value = parseEncoding(text, domain.width);
      if (!value)
        choiceError(top, "unknown case or out-of-range encoding '%s' for top-level choice port '%s' (domain '%s')",
                    text.c_str(), port.c_str(), domainName.c_str());
      env.emplace(port, *value);
    }
  }
  return {top, std::move(env)};
}

uint64_t ModuleElaborator::evaluate(const Expr& expr, const Env& parent) {
  if (auto value = std::get_if<uint64_t>(&expr)) return *value;
  return parent.at(std::get<std::string>(expr));
}

ModuleElaborator::ResolvedInstance ModuleElaborator::resolveInstance(PNode* instance, const Env& parent) const {
  const auto& info = instances.at(instance);
  PNode* target = info.target;
  if (info.choice) {
    const auto& choice = *info.choice;
    auto arm = choice.alternatives.find(evaluate(choice.selector, parent));
    if (arm != choice.alternatives.end()) target = arm->second;
  }
  Env env;
  for (const auto& [port, expr] : info.bindings) env.emplace(port, evaluate(expr, parent));
  return {target, std::move(env)};
}
