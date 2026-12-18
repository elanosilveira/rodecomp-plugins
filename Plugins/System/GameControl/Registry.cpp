#include "Registry.h"
#include "Explorer.h"
#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace gamecontrol {
namespace {
using J = Json;
constexpr auto obj = jsoncons::json_object_arg;
constexpr auto arr = jsoncons::json_array_arg;
using Error = std::invalid_argument;

std::string Text(const wchar_t* text) {
  const int count = WideCharToMultiByte(CP_UTF8,0,text,-1,nullptr,0,nullptr,nullptr);
  std::string result(count, '\0');
  if(count) {
    WideCharToMultiByte(CP_UTF8,0,text,-1,result.data(),count,nullptr,nullptr);
    result.pop_back();
  }
  return result;
}
}
// Adapt existing panel-only providers without making them declare or register their controls twice.
std::vector<Binding> Bind(const Provider& p) {
  std::vector<Binding> result;
  for(unsigned i=0;i<p.panel->count;++i) {
    const auto& c=p.panel->controls[i];
    std::string id;
    bool separator=false;
    for(unsigned char ch:Text(c.label)) {
      if(ch>='A' && ch<='Z') ch+='a'-'A';
      if((ch>='a' && ch<='z') || (ch>='0' && ch<='9')) {
        if(separator && !id.empty()) id+='_';
        id+=char(ch);
        separator=false;
      } else separator=true;
    }
    if(id.empty()) id="control";
    const auto base=id;
    for(unsigned n=2;std::any_of(result.begin(),result.end(),[&](const Binding& b){return b.id==id;});++n)
      id=base+"_"+std::to_string(n);
    result.push_back({std::move(id),&c});
  }
  return result;
}
namespace {
const Operation* Find(const Provider& p,bool data,const std::string& id) {
  if(!p.api) return nullptr;
  auto ops=data?p.api->datasets:p.api->actions;
  const auto count=data?p.api->datasetCount:p.api->actionCount;
  for(unsigned i=0;i<count;++i) if(id==ops[i].id) return ops+i;
  return nullptr;
}
J Meta(const Provider& p) {
  J caps(arr);
  bool props=false;
  for(unsigned i=0;i<p.panel->count;++i) {
    if(p.panel->controls[i].kind!=ControlKind::Action) props=true;
  }
  if(props) caps.push_back("properties");
  caps.push_back("actions");
  if(p.api && p.api->datasetCount) caps.push_back("datasets");
  if(p.panel->status || (p.api && p.api->status)) caps.push_back("status");
  return J(obj,{{"id",p.plugin},{"category",p.category},{"version",p.version},{"title",Text(p.panel->title)},
                {"saveable",bool(p.settings)},{"capabilities",std::move(caps)}});
}
J Schema(const Provider& p,const std::vector<Binding>& bindings) {
  J out=Meta(p), props(obj), actions(obj), data(obj);
  out["description"]=Text(p.panel->description);
  for(const auto& b:bindings) {
    const auto& c=*b.control;
    if(c.kind==ControlKind::Action) {
      actions[b.id]=J(obj,{{"description",Text(c.label)},{"parameters",J(obj)}});
      continue;
    }
    const char* type=c.kind==ControlKind::Toggle?"boolean":c.kind==ControlKind::Choice?"enum":c.kind==ControlKind::Time?"time":"integer";
    J prop(obj,{{"label",Text(c.label)},{"type",type},{"minimum",c.minimum},{"maximum",c.maximum}});
    prop["page"]=Text(b.page.c_str());
    if(c.kind==ControlKind::Choice) {
      J choices(arr);
      for(int i=0;i<=c.maximum;++i) choices.push_back(Text(c.choices[i]));
      prop["choices"]=std::move(choices);
    }
    props[b.id]=std::move(prop);
  }
  auto describe=[](J& dest,const Operation* ops,unsigned count) {
    for(unsigned i=0;i<count;++i) {
      const auto& op=ops[i];
      J params(obj);
      for(const auto& a:op.parameters) {
        if(!a.name) break;
        params[a.name]=J(obj,{{"description",a.description},{"type",a.type?a.type:"any"},{"optional",a.optional}});
      }
      J item(obj,{{"description",op.description},{"parameters",std::move(params)}});
      if(op.fields) {
        J fields(arr);
        std::string_view names(op.fields);
        while(!names.empty()) {
          auto end=names.find(',');
          fields.push_back(std::string(names.substr(0,end)));
          if(end==names.npos) break;
          names.remove_prefix(end+1);
        }
        item["fields"]=std::move(fields);
      }
      dest[op.id]=std::move(item);
    }
  };
  if(p.api) {
    describe(actions,p.api->actions,p.api->actionCount);
    describe(data,p.api->datasets,p.api->datasetCount);
  }
  actions["open_explorer"]=J(obj,{{"description","Open a generated view (Status, dataset or action ID). Empty page closes it."},
    {"parameters",J(obj,{{"page",J(obj,{{"type","string"},{"description","View name or empty to close"},{"optional",true}})}})}});
  out["properties"]=std::move(props);
  out["actions"]=std::move(actions);
  out["datasets"]=std::move(data);
  return out;
}
J Execute(const Operation& op,const J& args,CGameMode& game) {
  if(!args.is_object()) throw Error("arguments must be an object");
  size_t used=0;
  for(const auto& a:op.parameters) {
    if(!a.name) break;
    if(!args.contains(a.name)) {
      if(!a.optional) throw Error(std::string("Missing argument: ")+a.name);
      continue;
    }
    ++used;
    const auto& v=args.at(a.name);
    const std::string_view type=a.type?a.type:"any";
    if(type=="any" || (type=="integer" && v.is_uint64()) || (type=="signed" && v.is_int64()) ||
       (type=="number" && v.is_number()) || (type=="boolean" && v.is_bool()) || (type=="object" && v.is_object()) ||
       (type=="array" && v.is_array()) || (type=="string" && v.is_string() && v.as_string_view().find('\0')==std::string_view::npos)) continue;
    throw Error(std::string("Invalid argument: ")+a.name);
  }
  if(used!=args.size()) throw Error("Unexpected argument; see game_describe");
  bool ok=false;
  const auto input=args.to_string();
  const char* result=op.invoke(game,op.id,input.c_str(),&ok);
  if(!result || !ok) throw Error(result?result:"Extension returned no result");
  return J::parse(result);
}
J Property(const PanelControl& c,CGameMode& game) {
  const int value=c.read(game);
  if(c.kind==ControlKind::Toggle) return J(bool(value));
  if(c.kind==ControlKind::Choice && value>=0 && value<=c.maximum) return J(Text(c.choices[value]));
  return J(value);
}
int Decode(const Binding& b,const J& v) {
  const auto& c=*b.control;
  if(c.kind==ControlKind::Toggle && v.is_bool()) return v.as<bool>();
  if(c.kind==ControlKind::Choice && v.is_string()) {
    for(int i=0;i<=c.maximum;++i) if(Text(c.choices[i])==v.as_string()) return i;
  }
  if(v.is_int64() && v.as<int64_t>()>=c.minimum && v.as<int64_t>()<=c.maximum) return v.as<int>();
  throw Error("Invalid value for "+b.id+"; see game_describe");
}
J Status(const Provider& p,CGameMode& game) {
  if(p.api && p.api->status) {
    const auto* text=p.api->status(game);
    if(!text) throw Error("No status returned");
    return J::parse(text);
  }
  wchar_t line[256]={};
  if(p.panel->status) p.panel->status(game,line,256);
  return J(obj,{{"message",Text(line)}});
}
unsigned Index(std::string_view token) {
  unsigned n=0;
  const auto end=token.data()+token.size();
  const auto parsed=std::from_chars(token.data(),end,n);
  if(parsed.ec!=std::errc{} || parsed.ptr!=end) throw Error("Expected a nonnegative index");
  return n;
}
std::string Part(std::string_view& path) {
  const auto end=path.find_first_of("/.");
  std::string key(path.substr(0,end));
  path.remove_prefix(end==path.npos?path.size():end+1);
  return key;
}
J ReadPath(const Provider& p,const std::vector<Binding>& controls,CGameMode& game,std::string_view path) {
  auto key=Part(path);
  J root(obj);
  if(key=="explorer") root=J::parse(ViewState(p.plugin));
  else if(key=="status") root=Status(p,game);
  else if(const auto* op=Find(p,true,key)) {
    if(path.empty()) throw Error("Use game_query for a dataset or give a record index");
    const auto index=Index(Part(path));
    bool indexed=false;
    for(const auto& a:op->parameters) if(a.name && std::string_view(a.name)=="index") indexed=true;
    if(indexed) root=Execute(*op,J(obj,{{"index",index}}),game);
    else {
      auto rows=Execute(*op,J(obj),game);
      root=std::move(rows.at(index));
    }
  } else {
    if(key=="properties" && !path.empty()) key=Part(path);
    for(const auto& b:controls) if(b.id==key && b.control->kind!=ControlKind::Action) {
      if(!path.empty()) throw Error("A scalar property has no children");
      return Property(*b.control,game);
    }
    if(!key.empty() && key!="properties") throw Error("Unknown path: "+key);
    J properties(obj);
    for(const auto& b:controls) if(b.control->kind!=ControlKind::Action) properties[b.id]=Property(*b.control,game);
    if(key=="properties") return properties;
    return J(obj,{{"properties",std::move(properties)},{"status",Status(p,game)}});
  }
  if(path.empty()) return root;
  const auto* cursor=&root;
  while(!path.empty()) {
    const auto part=Part(path);
    cursor=cursor->is_array()?&cursor->at(Index(part)):&cursor->at(part);
  }
  return *cursor;
}
}

Json RunGeneric(Tool tool,const Json& args,CGameMode& game) {
  const auto& all=Providers();
  if(tool==Tool::Extensions) {
    J list(arr);
    for(const auto& p:all) list.push_back(Meta(p));
    return list;
  }
  const auto id=args.at("extension").as_string();
  auto it=std::find_if(all.begin(),all.end(),[&](const Provider& p){return p.plugin==id;});
  if(it==all.end()) throw Error("Unknown extension: "+id+"; see game_extensions");
  const Provider& p=*it;
  const auto& controls=p.bindings;
  if(tool==Tool::Describe) return Schema(p,controls);
  if(tool==Tool::Get) return ReadPath(p,controls,game,args.get_value_or<std::string>("path",""));
  if(tool==Tool::Set) {
    const bool save=args.get_value_or<bool>("save",false);
    if(save && !p.settings) throw Error("Extension does not support saving");
    std::vector<std::pair<const PanelControl*,int>> changes;
    for(const auto& field:args.at("values").object_range()) {
      auto b=std::find_if(controls.begin(),controls.end(),[&](const Binding& c){return c.id==field.key();});
      if(b==controls.end() || b->control->kind==ControlKind::Action) throw Error("Unknown property: "+std::string(field.key()));
      changes.emplace_back(b->control,Decode(*b,field.value()));
    }
    for(const auto& change:changes) change.first->apply(game,change.second);
    auto out=ReadPath(p,controls,game,{});
    if(save) out["saved"]=SaveProvider(p);
    return out;
  }
  const bool data=tool==Tool::Query;
  const auto key=args.at(data?"dataset":"action").as_string();
  const J empty(obj);
  const J& params=args.contains("arguments")?args.at("arguments"):empty;
  if(!data && key=="open_explorer") {
    if(params.size()>1 || (!params.empty() && (!params.contains("page") || !params.at("page").is_string())))
      throw Error("Expected a page name");
    ShowExtensionView(p.plugin,params.get_value_or<std::string>("page","Status"),game);
    return J::parse(ViewState(p.plugin));
  }
  if(const auto* op=Find(p,data,key)) {
    auto result=Execute(*op,params,game);
    if(data) return PageRecords(std::move(result),args);
    return result;
  }
  if(!data) for(const auto& b:controls) if(b.id==key && b.control->kind==ControlKind::Action) {
    if(!params.empty()) throw Error("This action takes no arguments");
    b.control->apply(game,0);
    return ReadPath(p,controls,game,{});
  }
  throw Error("Unknown operation: "+key+"; see game_describe");
}
}
