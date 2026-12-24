#ifndef MODULE_ELABORATOR_H
#define MODULE_ELABORATOR_H

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>

class PNode;

// Validate definitions once, then specialize each instance without modifying the shared AST.
class ModuleElaborator {
 public:
  using Env = std::map<std::string, uint64_t>;
  struct ResolvedInstance {
    PNode* module;
    Env env;
  };

  explicit ModuleElaborator(PNode* circuit);
  ResolvedInstance resolveTop(const std::map<std::string, std::string>& bindings) const;
  ResolvedInstance resolveInstance(PNode* instance, const Env& parent) const;

 private:
  struct Domain {
    int width;
    std::map<std::string, uint64_t> cases;
  };
  using Ports = std::map<std::string, std::string>;
  // Once domain-checked, a binding is either a constant encoding or a parent port name.
  using Expr = std::variant<uint64_t, std::string>;
  struct Selection {
    Expr selector;
    std::map<uint64_t, PNode*> alternatives;
  };
  struct Instance {
    PNode* target;
    std::optional<Selection> choice;
    std::map<std::string, Expr> bindings;
  };

  PNode* top = nullptr;
  std::map<std::string, PNode*> modules;
  std::map<std::string, Domain> domains;
  std::map<PNode*, Ports> ports;
  std::map<PNode*, Instance> instances;

  void addDomain(PNode* node);
  void collectPorts(PNode* module);
  void analyzeModule(PNode* module);
  PNode* lookupModule(PNode* node) const;
  uint64_t lookupCase(PNode* node, const std::string& domain) const;
  std::pair<std::string, Expr> parseExpr(PNode* node, const Ports& inputs) const;
  Selection parseSelection(PNode* node, PNode* target, const Ports& inputs) const;
  static uint64_t evaluate(const Expr& expr, const Env& parent);
};

#endif
