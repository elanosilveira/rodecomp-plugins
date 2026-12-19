#include "Registry.h"
#include <algorithm>
#include <stdexcept>

namespace gamecontrol {
namespace {
using J = Json;
bool Contains(std::string_view text, std::string_view part) {
  auto lower=[](char c){ return c>='A' && c<='Z' ? c+32 : int(c); };
  return part.empty() || std::search(text.begin(),text.end(),part.begin(),part.end(),
    [&](char a,char b){return lower(a)==lower(b);})!=text.end();
}
bool Search(const J& item, std::string_view part) {
  if(item.is_string()) return Contains(item.as_string_view(),part);
  if(item.is_object()) {
    for(const auto& f:item.object_range()) if(Search(f.value(),part)) return true;
  } else if(item.is_array()) {
    for(const auto& f:item.array_range()) if(Search(f,part)) return true;
  } else return Contains(item.to_string(),part);
  return false;
}
}

bool Matches(const Json& a,const std::string& op,const Json& b) {
  if(op=="==" || op=="eq") return a==b;
  if(op=="!=" || op=="ne") return a!=b;
  if(op=="contains" && b.is_string()) return Search(a,b.as_string_view());
  if(!(a.is_number() && b.is_number()) && !(a.is_string() && b.is_string()))
    throw std::invalid_argument("Ordered comparisons need two numbers or two strings.");
  if(op==">" || op=="gt") return a>b;
  if(op==">=" || op=="gte") return a>=b;
  if(op=="<" || op=="lt") return a<b;
  if(op=="<=" || op=="lte") return a<=b;
  throw std::invalid_argument("Unknown comparison: "+op);
}

Json PageRecords(Json records,const Json& args) {
  if(!records.is_array()) throw std::invalid_argument("Expected a dataset array. For record details use game_get.");
  const auto limit=args.get_value_or<uint64_t>("limit",50), offset=args.get_value_or<uint64_t>("offset",0);
  if(!limit || limit>256) throw std::invalid_argument("limit must be 1-256");
  const auto search=args.get_value_or<std::string>("search","");
  const auto sort=args.get_value_or<std::string>("sort","");
  const bool desc=args.get_value_or<bool>("descending",false);
  std::vector<std::string> fields;
  if(args.contains("fields")) for(const auto& f:args.at("fields").array_range()) {
    if(!f.is_string()) throw std::invalid_argument("fields must contain column names");
    fields.push_back(f.as_string());
  }
  auto accept=[&](const J& row){
    if(args.contains("filter")) for(const auto& f:args.at("filter").object_range()) {
      if(!row.contains(f.key())) return false;
      const auto& value=row.at(f.key());
      if(f.value().is_object()) {
        for(const auto& test:f.value().object_range())
          if(!Matches(value,std::string(test.key()),test.value())) return false;
      } else if(value!=f.value()) return false;
    }
    return search.empty() || Search(row,search);
  };
  // Sort pointers rather than copying the full dataset, and project only the requested page.
  std::vector<J*> rows;
  rows.reserve(records.size());
  for(auto& row:records.array_range()) if(accept(row)) rows.push_back(&row);
  if(!sort.empty()) std::stable_sort(rows.begin(),rows.end(),[&](const J* a,const J* b){
    if(!a->contains(sort)) return false;
    if(!b->contains(sort)) return true;
    return desc ? b->at(sort)<a->at(sort) : a->at(sort)<b->at(sort);
  });
  J items(jsoncons::json_array_arg);
  for(auto i=offset;i<rows.size() && i-offset<limit;++i) {
    J& row=*rows[size_t(i)];
    if(fields.empty()) items.push_back(std::move(row));
    else {
      J item(jsoncons::json_object_arg);
      for(const auto& key:fields) if(row.contains(key)) item.insert_or_assign(key,row.at(key));
      items.push_back(std::move(item));
    }
  }
  return J(jsoncons::json_object_arg,{{"offset",offset},{"total",rows.size()},{"items",std::move(items)}});
}
}
