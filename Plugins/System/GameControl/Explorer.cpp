// The window owns only schema and result snapshots. Messages change the view or queue work;
// only UpdateExplorer calls the same dispatcher as the generic tools, with a ready world.
#include "Explorer.h"
#include "Control.h"
#include "Client/Application/ApplicationWindow.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace gamecontrol {
namespace {
constexpr COLORREF background=RGB(31,31,31), surface=RGB(24,24,24), field=RGB(49,49,49),
  ink=RGB(225,225,225), muted=RGB(165,165,165), accent=RGB(0,120,212), error=RGB(255,132,132);
constexpr unsigned pageSize=50;
constexpr auto obj=jsoncons::json_object_arg;
enum class View { Status, Dataset, Action };
enum class Job { None, Describe, Run, Detail };
struct Page { View view; std::string name; };
struct Input {
  std::string name, type;
  std::wstring hint;
  bool optional;
  HWND label, editor;
  int choice=-1; // Boolean: omitted, false, true.
};
struct Explorer {
  HWND window, navigation, heading, description, hint, search, submit, previous, next, count, detail,
       table, tree, preview, message;
  HFONT font, bold, mono;
  int dpi=96, current=-1;
  bool ready=false, failed=false, descending=false;
  Job pending=Job::Describe;
  std::string extension, sort, detailPath;
  std::vector<Page> pages;
  std::vector<Input> inputs;
  std::vector<std::string> columns;
  Json schema, records, result;
  unsigned offset=0, total=0;
  View Mode() const { return current<0 ? View::Status : pages[current].view; }
  bool Table() const { return Mode()==View::Dataset; }
  const std::string& Name() const { return pages[current].name; }
} ui;

int Px(int n) { return MulDiv(n,ui.dpi,96); }
std::wstring Wide(std::string_view text) {
  if(text.empty()) return {};
  const int n=MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),nullptr,0);
  std::wstring s(n,L'\0');
  MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),s.data(),n);
  return s;
}
std::string Text(HWND control) {
  const int length=GetWindowTextLengthW(control);
  if(!length) return {};
  std::wstring w(length+1,L'\0');
  const int size=GetWindowTextW(control,w.data(),length+1);
  const int bytes=WideCharToMultiByte(CP_UTF8,0,w.data(),size,nullptr,0,nullptr,nullptr);
  std::string s(bytes,'\0');
  WideCharToMultiByte(CP_UTF8,0,w.data(),size,s.data(),bytes,nullptr,nullptr);
  return s;
}
void Message(const std::wstring& text,bool failed=false) {
  ui.failed=failed;
  SetWindowTextW(ui.message,text.c_str());
}
void Fill(HDC dc,const RECT& r,COLORREF color) {
  SetDCBrushColor(dc,color);
  FillRect(dc,&r,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}
void Label(HDC dc,RECT r,const wchar_t* text,HFONT font,COLORREF color,UINT align=DT_LEFT) {
  SetTextColor(dc,color); SetBkMode(dc,TRANSPARENT); SelectObject(dc,font);
  DrawTextW(dc,text,-1,&r,align|DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS|DT_NOPREFIX);
}
void DrawControl(const DRAWITEMSTRUCT& d) {
  RECT r=d.rcItem;
  const auto dc=d.hDC;
  if(d.hwndItem==ui.navigation) {
    if(d.itemID>=ui.pages.size()) return;
    const auto& page=ui.pages[d.itemID];
    const bool selected=(d.itemState&ODS_SELECTED)!=0;
    Fill(dc,r,selected?RGB(55,55,61):surface);
    if(selected) Fill(dc,{r.left,r.top,r.left+Px(3),r.bottom},accent);
    r.left+=Px(14); r.right-=Px(6);
    const auto kind=page.view==View::Dataset?L"DATASET":page.view==View::Action?L"ACTION":L"OVERVIEW";
    Label(dc,{r.left,r.top+Px(3),r.right,r.top+Px(21)},kind,ui.font,selected?RGB(115,194,255):muted);
    r.top+=Px(16);
    Label(dc,r,page.view==View::Status?L"Status & properties":Wide(page.name).c_str(),ui.bold,ink);
  } else {
    const bool enabled=!(d.itemState&ODS_DISABLED), primary=enabled && d.hwndItem==ui.submit;
    Fill(dc,r,d.itemState&ODS_SELECTED?RGB(66,66,66):primary?accent:field);
    wchar_t text[64]; GetWindowTextW(d.hwndItem,text,int(std::size(text)));
    Label(dc,r,text,ui.bold,enabled?ink:muted,DT_CENTER);
  }
  if(d.itemState&ODS_FOCUS) DrawFocusRect(dc,&d.rcItem);
}

// The game has its own message pump (no IsDialogMessage). Supply dialog navigation here.
LRESULT CALLBACK ChildProc(HWND window,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR,DWORD_PTR edit) {
  if(msg==WM_KEYDOWN) {
    if(wp==VK_TAB) {
      SetFocus(GetNextDlgTabItem(ui.window,window,(GetKeyState(VK_SHIFT)&0x8000)!=0));
      return 0;
    }
    if(wp==VK_ESCAPE) { CloseExplorer(); return 0; }
    if(wp==VK_RETURN && (window==ui.search || window==ui.submit)) {
      SendMessageW(ui.submit,BM_CLICK,0,0);
      return 0;
    }
  }
  if(msg==WM_CHAR && edit) {
    if(wp==1) { SendMessageW(window,EM_SETSEL,0,-1); return 0; }
    if(wp==VK_TAB || wp==VK_RETURN || wp==VK_ESCAPE) return 0;
  }
  // Header notifications go to the list view, not its parent.
  if(window==ui.table && msg==WM_NOTIFY && reinterpret_cast<NMHDR*>(lp)->code==NM_CUSTOMDRAW) {
    const auto& draw=*reinterpret_cast<NMCUSTOMDRAW*>(lp);
    if(draw.dwDrawStage==CDDS_PREPAINT) {
      Fill(draw.hdc,draw.rc,field);
      return CDRF_NOTIFYITEMDRAW;
    }
    if(draw.dwDrawStage==CDDS_ITEMPREPAINT && draw.dwItemSpec<ui.columns.size()) {
      const auto& key=ui.columns[draw.dwItemSpec];
      const bool sorted=key==ui.sort;
      auto text=Wide(key);
      if(sorted) text+=ui.descending?L"  \u25bc":L"  \u25b2";
      RECT box=draw.rc;
      Fill(draw.hdc,box,field); box.left+=Px(6); box.right-=Px(4);
      Label(draw.hdc,box,text.c_str(),ui.bold,sorted?RGB(115,194,255):ink);
      return CDRF_SKIPDEFAULT;
    }
  }
  return DefSubclassProc(window,msg,wp,lp);
}
HWND Child(const wchar_t* cls,const wchar_t* text,DWORD style,HFONT font=nullptr) {
  auto w=CreateWindowExW(0,cls,text,WS_CHILD|style,0,0,0,0,ui.window,nullptr,GetModuleHandleW(L"GameControl.dll"),nullptr);
  if(!w) throw std::runtime_error("Failed to create an explorer control.");
  SendMessageW(w,WM_SETFONT,reinterpret_cast<WPARAM>(font?font:ui.font),FALSE);
  const bool edit=!wcscmp(cls,L"EDIT");
  if(style&WS_TABSTOP) SetWindowSubclass(w,ChildProc,1,edit);
  if(edit) {
    SendMessageW(w,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELPARAM(Px(6),Px(6)));
    SendMessageW(w,EM_SETLIMITTEXT,0,0);
  }
  return w;
}
HWND Button(const wchar_t* text) { return Child(L"BUTTON",text,WS_TABSTOP|BS_OWNERDRAW); }
HWND Caption(const wchar_t* text) { return Child(L"STATIC",text,SS_NOPREFIX|SS_ENDELLIPSIS); }
void CreateControls() {
  auto font=[](int weight,const wchar_t* family,int size) {
    return CreateFontW(-Px(size),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,family);
  };
  ui.font=font(FW_NORMAL,L"Segoe UI",14);
  ui.bold=font(FW_SEMIBOLD,L"Segoe UI",14);
  ui.mono=font(FW_NORMAL,L"Consolas",14);
  ui.navigation=Child(L"LISTBOX",L"",WS_TABSTOP|WS_VSCROLL|LBS_NOTIFY|LBS_OWNERDRAWFIXED|LBS_HASSTRINGS|LBS_NOINTEGRALHEIGHT);
  SendMessageW(ui.navigation,LB_SETITEMHEIGHT,0,Px(44));
  ui.heading=Child(L"STATIC",Wide(ui.extension).c_str(),SS_NOPREFIX|SS_ENDELLIPSIS,ui.bold);
  ui.description=Child(L"STATIC",L"",SS_NOPREFIX);
  ui.hint=Caption(L"");
  ui.search=Child(L"EDIT",L"",WS_TABSTOP|ES_AUTOHSCROLL);
  ui.submit=Button(L"Refresh");
  ui.previous=Button(L"Previous"); ui.next=Button(L"Next"); ui.count=Caption(L"");
  ui.detail=Button(L"Details");
  ui.table=Child(WC_LISTVIEWW,L"",WS_TABSTOP|LVS_REPORT|LVS_SINGLESEL|LVS_SHOWSELALWAYS);
  ListView_SetExtendedListViewStyle(ui.table,LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER|LVS_EX_LABELTIP);
  ListView_SetBkColor(ui.table,surface); ListView_SetTextBkColor(ui.table,surface); ListView_SetTextColor(ui.table,ink);
  ui.tree=Child(WC_TREEVIEWW,L"",WS_TABSTOP|TVS_HASBUTTONS|TVS_LINESATROOT|TVS_HASLINES|TVS_SHOWSELALWAYS);
  TreeView_SetBkColor(ui.tree,surface); TreeView_SetTextColor(ui.tree,ink);
  TreeView_SetLineColor(ui.tree,RGB(95,95,95)); TreeView_SetItemHeight(ui.tree,Px(22));
  ui.preview=Child(L"EDIT",L"",WS_TABSTOP|ES_READONLY|ES_MULTILINE|WS_VSCROLL|ES_AUTOVSCROLL,ui.mono);
  ui.message=Child(L"EDIT",L"",ES_READONLY|ES_AUTOHSCROLL);
  EnableWindow(ui.submit,FALSE);
}
void Layout() {
  if(!ui.message) return;
  RECT r; GetClientRect(ui.window,&r);
  const int w=MulDiv(r.right,96,ui.dpi), h=MulDiv(r.bottom,96,ui.dpi);
  const int left=218, right=w-16, width=right-left, bottom=h-40;
  const bool data=ui.Table();
  auto put=[](HWND child,int x,int y,int width,int height,bool show=true) {
    if(show) MoveWindow(child,Px(x),Px(y),Px(width),Px(height),TRUE);
    ShowWindow(child,show?SW_SHOWNA:SW_HIDE);
  };
  put(ui.navigation,0,0,202,h);
  put(ui.heading,left,12,width,22); put(ui.description,left,36,width,40);
  const int across=std::clamp(width/210,3,5);
  const int cell=width/across;
  int y=80;
  for(int i=0;i<int(ui.inputs.size());++i) {
    const int x=left+(i%across)*cell;
    auto& p=ui.inputs[i];
    put(p.label,x,y,cell-8,20); put(p.editor,x,y+21,cell-8,24);
    if((i+1)%across==0 || i+1==int(ui.inputs.size())) y+=54;
  }
  put(ui.hint,left,y,width,22,!ui.inputs.empty());
  if(!ui.inputs.empty()) y+=26;
  put(ui.search,left,y+2,208,24,data);
  put(ui.submit,left+(data?216:0),y,94,28);
  put(ui.count,left+322,y+5,width-488,22,data);
  put(ui.previous,right-162,y,86,28,data); put(ui.next,right-68,y,68,28,data);
  y+=38;
  const int split=left+width*61/100;
  const int inspect=data?split+10:left;
  const int treeWidth=data?right-inspect:width/2-5;
  const int previewTop=data?y+(bottom-y)*65/100:y;
  put(ui.table,left,y,split-left,bottom-y,data);
  put(ui.tree,inspect,y,treeWidth,data?previewTop-y-8:bottom-y);
  const int valueX=data?inspect:left+treeWidth+10;
  put(ui.preview,valueX,previewTop,right-valueX,bottom-previewTop);
  put(ui.detail,right-86,h-34,86,28,data);
  put(ui.message,left,h-30,width-(data?96:0),22);
  InvalidateRect(ui.window,nullptr,TRUE);
}

// Tree nodes borrow from records/result until the tree is cleared. Populate deep arrays only
// on expansion; the text view also permits selection/copy of any subtree as standalone JSON.
HTREEITEM InsertNode(HTREEITEM parent,std::wstring key,const Json& value) {
  const bool group=value.is_object() || value.is_array();
  if(group) key+=(value.is_array()?L"  [":L"  {")+std::to_wstring(value.size())+(value.is_array()?L"]":L"}");
  else if(value.is_string()) key+=L":  "+Wide(value.as_string_view().substr(0,128));
  else key+=L":  "+Wide(value.to_string());
  TVINSERTSTRUCTW node{};
  node.hParent=parent; node.hInsertAfter=TVI_LAST;
  node.item.mask=TVIF_TEXT|TVIF_PARAM|TVIF_CHILDREN;
  node.item.pszText=key.data(); node.item.lParam=reinterpret_cast<LPARAM>(&value);
  node.item.cChildren=group && !value.empty();
  return reinterpret_cast<HTREEITEM>(SendMessageW(ui.tree,TVM_INSERTITEMW,0,reinterpret_cast<LPARAM>(&node)));
}
void Expand(const TVITEMW& item) {
  if(TreeView_GetChild(ui.tree,item.hItem)) return;
  const auto& value=*reinterpret_cast<const Json*>(item.lParam);
  if(value.is_object()) for(const auto& f:value.object_range()) InsertNode(item.hItem,Wide(f.key()),f.value());
  if(value.is_array()) for(size_t i=0;i<value.size();++i) InsertNode(item.hItem,std::to_wstring(i),value.at(i));
}
void Preview(const Json& value) {
  std::string json;
  jsoncons::encode_json_pretty(value,json,jsoncons::json_options().new_line_chars("\r\n").indent_size(2));
  SetWindowTextW(ui.preview,Wide(json).c_str());
}
void ClearTree() {
  TreeView_DeleteAllItems(ui.tree);
  SetWindowTextW(ui.preview,L"");
}
void Inspect(const std::wstring& label,const Json& value) {
  const auto root=InsertNode(TVI_ROOT,label,value);
  TreeView_Expand(ui.tree,root,TVE_EXPAND);
  TreeView_SelectItem(ui.tree,root);
}
void Paging() {
  const unsigned rows=unsigned(ui.records.size());
  EnableWindow(ui.previous,ui.offset!=0);
  EnableWindow(ui.next,ui.offset+rows<ui.total);
  std::wstring text=rows?std::to_wstring(ui.offset+1)+L"\u2013"+std::to_wstring(ui.offset+rows)+L" of "+std::to_wstring(ui.total):L"0 rows";
  SetWindowTextW(ui.count,text.c_str());
}
void ClearRows() {
  ListView_DeleteAllItems(ui.table);
  ClearTree();
  ui.records=Json(jsoncons::json_array_arg);
  ui.total=0; ui.detailPath.clear();
  EnableWindow(ui.detail,FALSE);
  Paging();
}
void SelectRow(int i) {
  const auto& row=ui.records.at(size_t(i));
  ui.detailPath.clear();
  for(const auto& p:ui.inputs) if(p.name=="index" && p.optional && row.contains("index") && row.at("index").is_uint64())
    ui.detailPath=ui.Name()+"/"+row.at("index").to_string();
  EnableWindow(ui.detail,!ui.detailPath.empty());
  ClearTree();
  Inspect(Wide(ui.Name())+L"  /  row "+std::to_wstring(ui.offset+i+1),row);
}
void ShowRows(Json response) {
  ui.total=response.at("total").as<unsigned>();
  ui.records=std::move(response.at("items"));
  Paging();
  int index=0;
  for(const auto& row:ui.records.array_range()) {
    for(int col=0;col<int(ui.columns.size());++col) {
      const auto& key=ui.columns[col];
      std::wstring text;
      if(row.contains(key)) {
        const auto& v=row.at(key);
        if(v.is_string()) text=Wide(v.as_string_view().substr(0,256));
        else if((v.is_array() || v.is_object()) && v.size()>6) text=std::to_wstring(v.size())+L" entries";
        else text=Wide(v.to_string());
      }
      LVITEMW item{}; item.mask=LVIF_TEXT; item.iItem=index; item.iSubItem=col; item.pszText=text.data();
      SendMessageW(ui.table,col?LVM_SETITEMW:LVM_INSERTITEMW,0,reinterpret_cast<LPARAM>(&item));
    }
    ++index;
  }
  if(index) ListView_SetItemState(ui.table,0,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
  Message(index?L"Click a column to sort. Select a row to inspect its fields.":L"No matching rows.");
}
void QueueRun(unsigned offset=0) {
  ui.offset=offset;
  ui.pending=Job::Run;
}
void SelectPage(int i) {
  ui.current=i; ui.sort.clear(); ui.descending=false; ui.offset=0; ui.pending=Job::None;
  for(auto& input:ui.inputs) { DestroyWindow(input.label); DestroyWindow(input.editor); }
  ui.inputs.clear();
  SetWindowTextW(ui.search,L"");
  ClearRows(); ui.result=Json();
  while(!ui.columns.empty()) { ListView_DeleteColumn(ui.table,0); ui.columns.pop_back(); }
  const auto& page=ui.pages[i];
  const bool status=page.view==View::Status;
  const auto title=Wide(ui.extension)+L"  /  "+(status?L"Status & properties":Wide(page.name));
  SetWindowTextW(ui.heading,title.c_str());
  SetWindowTextW(ui.submit,status?L"Refresh":ui.Table()?L"Search":L"Run action");
  bool required=false;
  const auto& info=status?ui.schema:ui.schema.at(ui.Table()?"datasets":"actions").at(page.name);
  SetWindowTextW(ui.description,Wide(info.at("description").as_string_view()).c_str());
  HWND after=ui.navigation;
  if(!status) for(const auto& param:info.at("parameters").object_range()) {
    const auto& def=param.value();
    Input input{std::string(param.key()),def.at("type").as_string(),Wide(def.at("description").as_string_view()),
                def.get_value_or<bool>("optional",false)};
    required|=!input.optional;
    auto label=Wide(input.name)+L"  ("+Wide(input.type)+L")"+(input.optional?L"":L" *");
    input.label=Caption(label.c_str());
    if(input.type=="boolean") input.editor=Button(input.optional?L"Not set":L"Choose true / false");
    else input.editor=Child(L"EDIT",L"",WS_TABSTOP|ES_AUTOHSCROLL|(input.type=="integer"?ES_NUMBER:0));
    SetWindowPos(input.editor,after,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
    after=input.editor;
    ui.inputs.push_back(std::move(input));
  }
  SetWindowTextW(ui.hint,L"* Required. Focus a field for help. Enter arrays and objects as JSON.");
  if(ui.Table()) for(const auto& fieldName:info.at("fields").array_range()) {
    auto key=fieldName.as_string();
    auto text=Wide(key);
    LVCOLUMNW col{}; col.mask=LVCF_TEXT|LVCF_WIDTH; col.pszText=text.data();
    col.cx=Px(std::clamp(54+int(key.size())*9,88,240));
    SendMessageW(ui.table,LVM_INSERTCOLUMNW,ui.columns.size(),reinterpret_cast<LPARAM>(&col));
    ui.columns.push_back(std::move(key));
  }
  Layout();
  Message(required?L"Fill in required arguments.":L"");
  if(page.view!=View::Action && !required) QueueRun();
}
void Describe(CGameMode& game) {
  ui.schema=RunGeneric(Tool::Describe,Json(obj,{{"extension",ui.extension}}),game);
  ui.pages={{View::Status,"Status"}};
  for(const auto& d:ui.schema.at("datasets").object_range()) ui.pages.push_back({View::Dataset,std::string(d.key())});
  for(const auto& a:ui.schema.at("actions").object_range()) if(a.key()!="open_explorer")
    ui.pages.push_back({View::Action,std::string(a.key())});
  SendMessageW(ui.navigation,LB_RESETCONTENT,0,0);
  for(const auto& p:ui.pages) SendMessageW(ui.navigation,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(Wide(p.name).c_str()));
  SendMessageW(ui.navigation,LB_SETCURSEL,0,0);
  SelectPage(0);
}
Json Arguments() {
  Json args(obj);
  for(const auto& p:ui.inputs) {
    if(p.type=="boolean") {
      if(p.choice>=0) args[p.name]=bool(p.choice);
      else if(!p.optional) throw std::invalid_argument("Choose true or false for "+p.name);
      continue;
    }
    auto text=Text(p.editor);
    if(p.optional && text.empty()) continue;
    if(p.type=="string") { args[p.name]=std::move(text); continue; }
    try {
      auto value=Json::parse(text);
      if((p.type=="integer" && value.is_uint64()) || (p.type=="signed" && value.is_int64()) ||
         (p.type=="number" && value.is_number()) || (p.type=="array" && value.is_array()) ||
         (p.type=="object" && value.is_object()) || p.type=="any") {
        args[p.name]=std::move(value);
        continue;
      }
    } catch(const jsoncons::ser_error&) {}
    throw std::invalid_argument(p.name+": expected "+p.type+" (JSON)");
  }
  return args;
}
void Run(Job job,CGameMode& game) {
  Json request(obj,{{"extension",ui.extension}});
  Tool tool=Tool::Get;
  auto label=Wide(ui.extension);
  if(job==Job::Detail) {
    request["path"]=ui.detailPath;
    label=Wide(ui.detailPath);
  } else if(ui.Mode()!=View::Status) {
    auto args=Arguments();
    label=Wide(ui.Name());
    if(ui.Table()) {
      if(args.contains("index")) {
        if(args.size()!=1) throw std::invalid_argument("An index lookup takes no other arguments.");
        auto path=ui.Name()+"/"+args.at("index").to_string();
        request["path"]=path; label=Wide(path);
      } else {
        tool=Tool::Query;
        request["dataset"]=ui.Name(); request["arguments"]=std::move(args);
        request["search"]=Text(ui.search); request["sort"]=ui.sort; request["descending"]=ui.descending;
        request["offset"]=ui.offset; request["limit"]=pageSize;
      }
    } else {
      tool=Tool::Invoke;
      request["action"]=ui.Name(); request["arguments"]=std::move(args);
    }
  }
  if(job!=Job::Detail) ClearRows();
  // An action may open a modal window and pump messages while it runs.
  const auto window=ui.window;
  const auto page=ui.current;
  auto value=RunGeneric(tool,request,game);
  if(ui.window!=window || ui.current!=page) return;
  if(tool==Tool::Query) {
    if(ui.offset && value.at("items").empty()) {
      const auto total=value.at("total").as<unsigned>();
      if(total) { QueueRun((total-1)/pageSize*pageSize); return; }
      ui.offset=0;
    }
    ShowRows(std::move(value));
  } else {
    if(job==Job::Detail) ClearTree();
    ui.result=std::move(value);
    Inspect(label,ui.result);
    Message(tool==Tool::Invoke?L"Action completed.":L"Select a field to view or copy its JSON.");
  }
}
void FiltersChanged() {
  ui.offset=0;
  EnableWindow(ui.previous,FALSE); EnableWindow(ui.next,FALSE);
}
void Command(HWND control,int code) {
  if(control==ui.navigation && code==LBN_SELCHANGE) {
    const auto i=SendMessageW(control,LB_GETCURSEL,0,0);
    if(i!=LB_ERR && i!=ui.current) SelectPage(int(i));
  } else if(control==ui.search && code==EN_CHANGE) {
    FiltersChanged();
  } else if(control==ui.submit && code==BN_CLICKED) {
    if(ui.current<0) ui.pending=Job::Describe;
    else QueueRun();
  } else if(control==ui.previous && code==BN_CLICKED) QueueRun(ui.offset>=pageSize?ui.offset-pageSize:0);
  else if(control==ui.next && code==BN_CLICKED) QueueRun(ui.offset+pageSize);
  else if(control==ui.detail && code==BN_CLICKED) ui.pending=Job::Detail;
  else for(auto& p:ui.inputs) if(control==p.editor) {
    if(ui.Table() && (code==EN_CHANGE || code==BN_CLICKED)) FiltersChanged();
    if(code==EN_SETFOCUS || code==BN_CLICKED) SetWindowTextW(ui.hint,p.hint.c_str());
    if(p.type=="boolean" && code==BN_CLICKED) {
      p.choice=p.choice<0?1:p.choice==1?0:p.optional?-1:1;
      SetWindowTextW(p.editor,p.choice<0?L"Not set":p.choice?L"True":L"False");
    }
    break;
  }
}
void Notify(const NMHDR& header) {
  if(header.hwndFrom==ui.table && ui.ready) {
    if(header.code==LVN_COLUMNCLICK) {
      const auto col=reinterpret_cast<const NMLISTVIEW&>(header).iSubItem;
      const auto& key=ui.columns.at(col);
      ui.descending=ui.sort==key && !ui.descending; ui.sort=key;
      InvalidateRect(ListView_GetHeader(ui.table),nullptr,TRUE);
      QueueRun();
    } else if(header.code==LVN_ITEMCHANGED) {
      const auto& item=reinterpret_cast<const NMLISTVIEW&>(header);
      if((item.uNewState&LVIS_SELECTED) && !(item.uOldState&LVIS_SELECTED)) SelectRow(item.iItem);
    } else if(header.code==LVN_ITEMACTIVATE && !ui.detailPath.empty()) ui.pending=Job::Detail;
  } else if(header.hwndFrom==ui.tree) {
    if(header.code==TVN_ITEMEXPANDINGW) {
      const auto& event=reinterpret_cast<const NMTREEVIEWW&>(header);
      if(event.action==TVE_EXPAND) Expand(event.itemNew);
    } else if(header.code==TVN_SELCHANGEDW) {
      const auto& item=reinterpret_cast<const NMTREEVIEWW&>(header).itemNew;
      if(item.lParam) Preview(*reinterpret_cast<const Json*>(item.lParam));
    }
  }
}
LRESULT CALLBACK Proc(HWND window,UINT msg,WPARAM wp,LPARAM lp) {
  try {
    switch(msg) {
    case WM_CREATE: ui.window=window; CreateControls(); return 0;
    case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize={Px(930),Px(640)}; return 0;
    case WM_SIZE: if(wp!=SIZE_MINIMIZED) Layout(); return 0;
    case WM_ERASEBKGND: {
      RECT r; GetClientRect(window,&r); Fill(reinterpret_cast<HDC>(wp),r,background); return 1;
    }
    case WM_CTLCOLOREDIT: case WM_CTLCOLORSTATIC: case WM_CTLCOLORLISTBOX: {
      const auto dc=reinterpret_cast<HDC>(wp);
      const auto child=reinterpret_cast<HWND>(lp);
      const auto bg=msg==WM_CTLCOLOREDIT?field:child==ui.preview || child==ui.navigation?surface:background;
      SetTextColor(dc,child==ui.message && ui.failed?error:child==ui.description || child==ui.hint?muted:ink);
      SetBkColor(dc,bg); SetDCBrushColor(dc,bg);
      return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    }
    case WM_DRAWITEM: DrawControl(*reinterpret_cast<DRAWITEMSTRUCT*>(lp)); return TRUE;
    case WM_COMMAND: Command(reinterpret_cast<HWND>(lp),HIWORD(wp)); return 0;
    case WM_NOTIFYFORMAT: return NFR_UNICODE;
    case WM_NOTIFY: Notify(*reinterpret_cast<NMHDR*>(lp)); return 0;
    case WM_CLOSE: CloseExplorer(); return 0;
    case WM_NCDESTROY:
      DeleteObject(ui.font); DeleteObject(ui.bold); DeleteObject(ui.mono);
      ui=Explorer{};
      break;
    }
  } catch(const std::exception& e) {
    if(msg==WM_CREATE) return -1;
    Message(Wide(e.what()),true);
  }
  return DefWindowProcW(window,msg,wp,lp);
}
} // namespace

void OpenExplorer(HWND owner,const std::string& extension) {
  if(ui.window && ui.extension==extension) { SetForegroundWindow(ui.window); return; }
  CloseExplorer();
  INITCOMMONCONTROLSEX init{sizeof(init),ICC_LISTVIEW_CLASSES|ICC_TREEVIEW_CLASSES};
  InitCommonControlsEx(&init);
  WNDCLASSW cls{};
  cls.hInstance=GetModuleHandleW(L"GameControl.dll"); cls.lpszClassName=L"RoGameControlExplorer";
  cls.lpfnWndProc=Proc; cls.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));
  if(!RegisterClassW(&cls) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) {
    MessageBoxW(owner,L"Could not register the extension browser.",L"GameControl",MB_ICONERROR); return;
  }
  ui.extension=extension;
  MONITORINFO info{sizeof(info)}; GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&info);
  const auto& work=info.rcWork;
  const int width=work.right-work.left,height=work.bottom-work.top;
  auto dc=GetDC(owner);
  ui.dpi=std::min({GetDeviceCaps(dc,LOGPIXELSY),96*width/930,96*height/640});
  ReleaseDC(owner,dc);
  const int w=std::min(width,Px(1140)),h=std::min(height,Px(760));
  const auto title=L"GameControl  /  "+Wide(extension);
  HWND window=CreateWindowExW(WS_EX_TOOLWINDOW,cls.lpszClassName,title.c_str(),
    WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_MAXIMIZEBOX|WS_CLIPCHILDREN,
    work.left+(width-w)/2,work.top+(height-h)/2,w,h,owner,nullptr,cls.hInstance,nullptr);
  if(!window) { MessageBoxW(owner,L"Could not open the extension browser.",L"GameControl",MB_ICONERROR); return; }
  const BOOL dark=TRUE;
  DwmSetWindowAttribute(window,20,&dark,sizeof(dark)); // DWMWA_USE_IMMERSIVE_DARK_MODE
  Message(L"Enter a map to inspect this extension.");
  ShowWindow(window,SW_SHOW);
  SetFocus(ui.navigation);
}
void UpdateExplorer(CGameMode* game) {
  if(!ui.window) return;
  if(!game) {
    if(ui.ready) {
      ui.ready=false; ui.pending=Job::Describe;
      EnableWindow(ui.submit,FALSE); EnableWindow(ui.navigation,FALSE);
      ClearRows(); Message(L"Enter a map to inspect this extension.");
    }
    return;
  }
  if(!ui.ready) {
    ui.ready=true;
    ui.pending=Job::Describe;
    EnableWindow(ui.submit,TRUE); EnableWindow(ui.navigation,TRUE);
  }
  const auto job=ui.pending;
  if(job==Job::None) return;
  ui.pending=Job::None;
  try {
    if(job==Job::Describe) Describe(*game);
    else Run(job,*game);
  } catch(const std::exception& e) { Message(Wide(e.what()),true); }
}
void CloseExplorer() {
  if(ui.window) DestroyWindow(ui.window);
}
std::string ViewState(const std::string& extension) {
  if(!ui.window || ui.extension!=extension) return "{\"open\":false}";
  return Json(obj,{{"open",bool(IsWindowVisible(ui.window))},{"page",ui.current<0?"":ui.Name()},
                   {"rows",ListView_GetItemCount(ui.table)},{"nodes",TreeView_GetCount(ui.tree)},
                   {"inputs",ui.inputs.size()},{"error",ui.failed?Text(ui.message):""}}).to_string();
}
void ShowExtensionView(const std::string& extension,const std::string& page,CGameMode& game) {
  if(page.empty()) {
    if(ui.extension==extension) CloseExplorer();
    return;
  }
  OpenExplorer(hWnd,extension);
  if(!ui.window) throw std::runtime_error("Explorer unavailable");
  UpdateExplorer(&game);
  for(size_t i=0;i<ui.pages.size();++i) if(ui.pages[i].name==page) {
    SendMessageW(ui.navigation,LB_SETCURSEL,i,0);
    SelectPage(int(i));
    UpdateExplorer(&game);
    return;
  }
  throw std::invalid_argument("Unknown explorer page");
}
} // namespace gamecontrol
