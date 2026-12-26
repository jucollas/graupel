#include "exec/plan.h"

namespace graupel {

namespace {

std::string join_names(const std::vector<std::string>& names) {
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i > 0) out += ", ";
    out += names[i];
  }
  return out;
}

void print(const PlanNode& n, int depth, std::string& out) {
  out.append(static_cast<size_t>(depth) * 2, ' ');
  switch (n.kind) {
    case PlanKind::Scan: out += "Scan " + n.table + " [" + join_names(n.columns) + "]\n"; break;
    case PlanKind::Filter: out += "Filter " + n.predicate->to_sql() + "\n"; break;
    case PlanKind::Project: {
      out += "Project [";
      for (size_t i = 0; i < n.projections.size(); ++i) {
        if (i > 0) out += ", ";
        out += n.projections[i].expr->to_sql() + " AS " + n.projections[i].name;
      }
      out += "]\n";
      break;
    }
    case PlanKind::Join:
      out += std::string(n.join_type == JoinType::Inner ? "HashJoin" : "SemiJoin") + " " + n.probe_key + " = " +
             n.build_key;
      if (!n.payload.empty()) out += " payload [" + join_names(n.payload) + "]";
      out += "\n";
      break;
    case PlanKind::Aggregate: {
      out += "Aggregate group by [" + join_names(n.group_by) + "] [";
      for (size_t i = 0; i < n.aggregates.size(); ++i) {
        if (i > 0) out += ", ";
        out += n.aggregates[i].to_sql() + " AS " + n.aggregates[i].name;
      }
      out += "]\n";
      break;
    }
  }
  for (const auto& c : n.children) print(*c, depth + 1, out);
}

std::shared_ptr<PlanNode> derive(PlanKind kind, std::shared_ptr<const PlanNode> child) {
  auto n = std::make_shared<PlanNode>();
  n->kind = kind;
  n->children.push_back(std::move(child));
  return n;
}

}  // namespace

Plan Plan::scan(std::string table, std::vector<std::string> columns) {
  auto n = std::make_shared<PlanNode>();
  n->kind = PlanKind::Scan;
  n->table = std::move(table);
  n->columns = std::move(columns);
  return Plan(n);
}

Plan Plan::filter(ExprPtr predicate) const {
  auto n = derive(PlanKind::Filter, node_);
  n->predicate = std::move(predicate);
  return Plan(n);
}

Plan Plan::project(std::vector<NamedExpr> exprs) const {
  auto n = derive(PlanKind::Project, node_);
  n->projections = std::move(exprs);
  return Plan(n);
}

Plan Plan::join(const Plan& build, std::string probe_key, std::string build_key,
                std::vector<std::string> payload) const {
  auto n = derive(PlanKind::Join, node_);
  n->children.push_back(build.node_);
  n->join_type = JoinType::Inner;
  n->probe_key = std::move(probe_key);
  n->build_key = std::move(build_key);
  n->payload = std::move(payload);
  return Plan(n);
}

Plan Plan::semi_join(const Plan& build, std::string probe_key, std::string build_key) const {
  auto n = derive(PlanKind::Join, node_);
  n->children.push_back(build.node_);
  n->join_type = JoinType::Semi;
  n->probe_key = std::move(probe_key);
  n->build_key = std::move(build_key);
  return Plan(n);
}

Plan Plan::aggregate(std::vector<std::string> group_by, std::vector<AggregateSpec> aggregates) const {
  auto n = derive(PlanKind::Aggregate, node_);
  n->group_by = std::move(group_by);
  n->aggregates = std::move(aggregates);
  return Plan(n);
}

std::string Plan::to_string() const {
  std::string out;
  print(*node_, 0, out);
  return out;
}

}  // namespace graupel
