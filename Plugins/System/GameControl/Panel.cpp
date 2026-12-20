// WindowProc reserves plain Pause/Break while GameControl is enabled (the game never reads it; Insert would sit,
// as the game polls it outside WindowProc). An owned,
// non-activating palette leaves focus in the game. Only UpdatePanel calls plugins.
#include "Control.h"
#include "Registry.h"
#include "Explorer.h"
#include "RoPlugin.h"
#include "Client/Application/ApplicationWindow.h"
#include "Client/Mode/CGameMode.h"
#include <algorithm>
#include <array>
#include <set>
#include <deque>
#include <string>
#include <vector>

namespace gamecontrol {
namespace {
constexpr unsigned capacity = 256;
struct Event {
  SYSTEMTIME time;
  const char* name;
  ULONGLONG elapsed;
  bool failed;
};
SRWLOCK logLock = SRWLOCK_INIT;
Event logRing[capacity];
unsigned head, used, revision;
std::vector<const ExtensionPanel*> panels;
// Index-aligned with panels: plugin name and optional settings export.
std::vector<Provider> owners;
decltype(&WindowProc) nextProc;
HWND palette;
const RoHostApi* hostApi;
// Dark theme in 96-DPI logical units: a title bar (endpoint, close), a sidebar with the activity log and every
// panel grouped by its plugin's category, and the selected page: heading with its actions, then its content.
constexpr int width = 860, height = 560;
constexpr int titleH = 40, editX = 220;
constexpr int headY = titleH, contentL = editX + 28, contentR = width - 28, bodyTop = headY + 116, bodyBottom = height - 12;
constexpr int trackStart = contentL + 230, trackEnd = contentR - 128;
constexpr COLORREF chrome = RGB(24,24,24), editor = RGB(31,31,31), line = RGB(43,43,43), field = RGB(49,49,49),
  fieldEdge = RGB(60,60,60), hoverBg = RGB(45,46,48), selectBg = RGB(55,55,61), ink = RGB(204,204,204),
  white = RGB(255,255,255), dim = RGB(157,157,157), faint = RGB(100,100,100), accent = RGB(0,120,212),
  accentHot = RGB(2,110,193), green = RGB(137,209,133), red = RGB(241,76,76), closeHot = RGB(232,17,35),
  thumbBg = RGB(70,70,70);
HFONT regular, bold, mono, heading, caption, icons, iconsSmall, iconsTiny;
int dpi = 96;
int Px(int n) { return MulDiv(n,dpi,96); }
int Logical(int n) { return MulDiv(n,96,dpi); }
int page = -1, offset, sideScroll, sideHeight, contentHeight;
bool paused, failures, visible, ready;
unsigned seen;
ULONGLONG refresh;
std::vector<Event> snapshot;
std::vector<int> values;
// Layout is independent of the extension registry: MCP IDs and persistence stay with the original provider.
struct Section {
  unsigned owner;
  int first, end;
  bool folded=false;
  std::wstring status;
  void (*restoreOne)(unsigned)=nullptr;
};
struct Page {
  std::string category;
  std::wstring title;
  std::vector<Section> sections;
  std::vector<const PanelControl*> controls;
};
std::vector<Page> pages;
std::wstring notice;
ULONGLONG noticeUntil;

enum class Action { None, Hide, Page, Pause, Errors, Copy, Clear, Control, Save, Fold, SectionFold, Restore };
std::set<std::string> expandedCategories; // sidebar categories opened this session
struct Button { RECT box; Action action; int id, value; bool slider=false; };
std::vector<Button> buttons;
int hover = -1;
int dragging = -1;
RECT clipBox = {0,0,width,height};
struct Change { const PanelControl* control; int value; void (*restore)(unsigned)=nullptr; };
std::vector<Change> pending;
int saveRequested=-1;

void Fill(HDC dc, RECT rect, COLORREF paint) {
  SetDCBrushColor(dc,paint);
  FillRect(dc,&rect,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}
void Round(HDC dc, RECT r, COLORREF paint, int radius, COLORREF edge) {
  SelectObject(dc,GetStockObject(DC_BRUSH)); SelectObject(dc,GetStockObject(DC_PEN));
  SetDCBrushColor(dc,paint); SetDCPenColor(dc,edge);
  RoundRect(dc,r.left,r.top,r.right,r.bottom,radius,radius);
}
void Round(HDC dc, RECT r, COLORREF paint, int radius) { Round(dc,r,paint,radius,paint); }
void Label(HDC dc, RECT rect, const wchar_t* text, COLORREF color, HFONT font, UINT align = DT_LEFT) {
  SetTextColor(dc,color);
  SelectObject(dc,font);
  DrawTextW(dc,text,-1,&rect,DT_NOPREFIX|DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS|align);
}
void Glyph(HDC dc, RECT rect, wchar_t glyph, COLORREF color, HFONT font) {
  const wchar_t text[2] = {glyph,0};
  Label(dc,rect,text,color,font,DT_CENTER);
}
int TextWidth(HDC dc, const wchar_t* text, HFONT font) {
  SelectObject(dc,font);
  SIZE size{};
  GetTextExtentPoint32W(dc,text,static_cast<int>(wcslen(text)),&size);
  return size.cx;
}
// Registers a hit box, clipped to the scrolled area being drawn; true when the pointer is over it.
bool Push(RECT box, Action action, int id = 0, int value = 0, bool slider = false) {
  RECT shown;
  if (!IntersectRect(&shown,&box,&clipBox)) return false;
  const bool hot = hover == static_cast<int>(buttons.size());
  buttons.push_back({shown,action,id,value,slider});
  return hot;
}
enum class Look { Secondary, Primary, Ghost };
void ButtonAt(HDC dc, RECT r, const wchar_t* text, Action action, int id = 0, int value = 0, wchar_t glyph = 0, Look look = Look::Secondary) {
  const bool hot = Push(r,action,id,value);
  if (look == Look::Primary) Round(dc,r,hot ? accentHot : accent,6);
  else if (look == Look::Secondary) Round(dc,r,hot ? RGB(69,69,69) : field,6,hot ? RGB(90,90,90) : fieldEdge);
  else if (hot) Round(dc,r,hoverBg,6);
  const COLORREF color = look == Look::Primary ? white : ink;
  const int textW = *text ? TextWidth(dc,text,regular) : 0;
  int x = (r.left + r.right - ((glyph ? 16 : 0) + (glyph && textW ? 8 : 0) + textW)) / 2;
  if (glyph==L'\x25AD') {
    const int top=(r.top+r.bottom)/2-6;
    for(int k=0;k<=15;k+=3) {
      Fill(dc,{x+k,top,x+k+2,top+2},color);
      Fill(dc,{x+k,top+12,x+k+2,top+14},color);
    }
    for(int k=3;k<12;k+=3) {
      Fill(dc,{x,top+k,x+2,top+k+2},color);
      Fill(dc,{x+15,top+k,x+17,top+k+2},color);
    }
    x+=24;
  } else if (glyph) { Glyph(dc,{x,r.top,x+16,r.bottom},glyph,color,iconsSmall); x += 24; }
  if (textW) Label(dc,{x,r.top,x+textW+2,r.bottom},text,color,regular);
}
void ScrollThumb(HDC dc, int x, int top, int bottom, int scroll, int total) {
  const int view = bottom-top, h = std::max(24,view*view/total);
  const int y = top+MulDiv(scroll,view-h,std::max(1,total-view));
  Round(dc,{x,y,x+5,y+h},thumbBg,5);
}
void Redraw() { InvalidateRect(palette,nullptr,FALSE); }
void CaptureLog() {
  if (paused) return;
  AcquireSRWLockShared(&logLock);
  if (seen != revision) {
    snapshot.clear();
    for (unsigned i=0;i<used;++i) {
      const auto& e=logRing[(head+capacity-1-i)%capacity];
      if (!failures || e.failed) snapshot.push_back(e);
    }
    seen=revision;
    ReleaseSRWLockShared(&logLock);
    Redraw();
  } else ReleaseSRWLockShared(&logLock);
}
void CopyLog() {
  std::wstring text=L"Time\tMCP tool\tResult\tDuration (ms)\r\n";
  for (const auto& e:snapshot) {
    wchar_t row[256];
    swprintf_s(row,L"%02u:%02u:%02u\t%.160hs\t%s\t%llu\r\n",e.time.wHour,e.time.wMinute,e.time.wSecond,e.name,e.failed?L"Error":L"OK",e.elapsed);
    text+=row;
  }
  bool copied=false;
  if (OpenClipboard(palette)) {
    const size_t bytes=(text.size()+1)*sizeof(wchar_t);
    HGLOBAL data=GlobalAlloc(GMEM_MOVEABLE,bytes);
    if (data) {
      if (void* dest=GlobalLock(data)) {
        memcpy(dest,text.c_str(),bytes);
        GlobalUnlock(data);
        copied=EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,data);
      }
      if (!copied) GlobalFree(data);
    }
    CloseClipboard();
  }
  notice=copied?L"Copied filtered log":L"Clipboard unavailable";
  noticeUntil=refresh+1800;
}

// One Segoe MDL2 Assets glyph per plugin category (the Plugins/<Category> folders).
wchar_t CategoryIcon(const std::string& category) {
  static constexpr struct { const char* name; wchar_t glyph; } table[] = {
    {"Audio",0xE767},{"Camera",0xE722},{"Character",0xE77B},{"Chat",0xE8BD},{"Data",0xE7B8},{"Graphics",0xE790},
    {"Interface",0xE8A1},{"Login",0xE72E},{"Network",0xE968},{"Performance",0xE945},{"System",0xE713},{"Window",0xE7F4}};
  for (const auto& entry : table) if (category == entry.name) return entry.glyph;
  return 0xE74C;
}
// The first Action control named "Restore ..." becomes a heading button.
int RestoreControl(const ExtensionPanel& p) {
  for (unsigned i=0;i<p.count;++i)
    if (p.controls[i].kind==ControlKind::Action && !wcsncmp(p.controls[i].label,L"Restore",7)) return int(i);
  return -1;
}

void TitleBar(HDC dc) {
  Fill(dc,{0,0,width,titleH},chrome);
  Glyph(dc,{12,0,36,titleH},0xE9E9,accent,iconsSmall);
  Label(dc,{42,0,240,titleH},L"GameControl",ink,bold);
  wchar_t text[96];
  swprintf_s(text,L"MCP 127.0.0.1:%d   \u00B7   PID %lu   \u00B7   Pause hides",ServerPort(),GetCurrentProcessId());
  Label(dc,{240,0,width-58,titleH},text,dim,regular,DT_RIGHT);
  const RECT close={width-46,0,width,titleH};
  const bool hot=Push(close,Action::Hide);
  if (hot) Fill(dc,close,closeHot);
  Glyph(dc,close,0xE8BB,hot?white:ink,iconsTiny);
  Fill(dc,{0,titleH-1,width,titleH},line);
}
void Row(HDC dc, int y, int id, const wchar_t* text, wchar_t glyph) {
  const RECT r={8,y,editX-12,y+26};
  const bool hot=Push(r,Action::Page,id), selected=page==id;
  if (selected) Round(dc,r,selectBg,6); else if (hot) Round(dc,r,hoverBg,6);
  if (selected) Round(dc,{r.left,r.top+6,r.left+3,r.bottom-6},accent,3);
  int x=r.left+14;
  if (glyph) { Glyph(dc,{x,y,x+18,y+26},glyph,selected?accent:dim,iconsSmall); x+=26; }
  else x+=12;
  Label(dc,{x,y,r.right-8,y+26},text,selected?white:ink,regular);
}
void Sidebar(HDC dc) {
  Fill(dc,{0,titleH,editX,height},chrome);
  Fill(dc,{editX-1,titleH,editX,height},line);
  const int top=titleH+8, bottom=height;
  sideScroll=std::clamp(sideScroll,0,std::max(0,sideHeight-(bottom-top)));
  clipBox={0,top,editX,bottom};
  IntersectClipRect(dc,0,top,editX,bottom);
  int y=top-sideScroll;
  Row(dc,y,-1,L"Activity log",0xE81C); y+=34;
  const std::string* group=nullptr;
  for (int i=0;i<int(pages.size());++i) {
    const std::string& category=pages[i].category;
    const bool closed=expandedCategories.count(category)==0;
    if (!group || *group!=category) {
      group=&category;
      std::wstring name(category.begin(),category.end());
      for (auto& ch : name) ch=towupper(ch);
      // The heading folds its category; the id is the first panel of the group.
      const RECT r={8,y+4,editX-12,y+28};
      const bool hot=Push(r,Action::Fold,i);
      if (hot) Round(dc,r,hoverBg,6);
      Glyph(dc,{16,y+6,34,y+28},CategoryIcon(category),hot?ink:dim,iconsSmall);
      Label(dc,{40,y+6,editX-36,y+28},name.empty()?L"OTHER":name.c_str(),hot?ink:dim,caption);
      Glyph(dc,{editX-36,y+6,editX-18,y+28},closed?0xE76C:0xE70D,dim,iconsTiny);
      y+=30;
    }
    if (closed) continue;
    Row(dc,y,i,pages[i].title.c_str(),0); y+=26;
  }
  if (pages.empty()) { Label(dc,{20,y,editX-10,y+26},L"No plugin panels",dim,regular); y+=26; }
  sideHeight=y+sideScroll-top+8;
  SelectClipRgn(dc,nullptr);
  clipBox={0,0,width,height};
  if (sideHeight>bottom-top) ScrollThumb(dc,editX-9,top,bottom,sideScroll,sideHeight);
}
// Heading buttons are laid out right to left; returns the next free right edge.
int HeadButton(HDC dc, int right, const wchar_t* text, wchar_t glyph, Action action, int id, Look look) {
  const int w=TextWidth(dc,text,regular)+44;
  ButtonAt(dc,{right-w,headY+18,right,headY+46},text,action,id,0,glyph,look);
  return right-w-6;
}
void Heading(HDC dc, const wchar_t* title, const wchar_t* description, int right, const wchar_t* aside = nullptr) {
  Label(dc,{contentL,headY+12,right-8,headY+52},title,white,heading);
  if (!notice.empty()) {
    Glyph(dc,{contentL,headY+52,contentL+16,headY+74},0xE73E,green,iconsSmall);
    Label(dc,{contentL+22,headY+52,contentR,headY+74},notice.c_str(),green,regular);
  } else Label(dc,{contentL,headY+52,aside?contentR-160:contentR,headY+74},description,dim,regular);
  if (aside) Label(dc,{contentR-160,headY+52,contentR,headY+74},aside,dim,regular,DT_RIGHT);
}

constexpr int rows = (bodyBottom-(headY+110))/24;
void Activity(HDC dc) {
  int right=contentR;
  right=HeadButton(dc,right,L"Clear",0xE74D,Action::Clear,0,Look::Ghost);
  right=HeadButton(dc,right,L"Copy",0xE8C8,Action::Copy,0,Look::Ghost);
  right=HeadButton(dc,right,paused?L"Resume":L"Pause",paused?0xE768:0xE769,Action::Pause,0,paused?Look::Primary:Look::Ghost);
  right=HeadButton(dc,right,L"Errors only",0xE71C,Action::Errors,0,failures?Look::Primary:Look::Ghost);
  const int count=static_cast<int>(snapshot.size());
  offset=std::clamp(offset,0,std::max(0,count-rows));
  wchar_t text[160];
  swprintf_s(text,L"%s  %d\u2013%d of %d",paused?L"Paused":L"Live",count?offset+1:0,std::min(count,offset+rows),count);
  Heading(dc,L"Activity log",L"MCP calls this session. Arguments and replies are never recorded.",right,text);
  const int top=headY+84;
  Label(dc,{contentL,top,contentL+84,top+24},L"TIME",dim,caption);
  Label(dc,{contentL+92,top,contentR-220,top+24},L"MCP TOOL",dim,caption);
  Label(dc,{contentR-210,top,contentR-110,top+24},L"RESULT",dim,caption);
  Label(dc,{contentR-100,top,contentR,top+24},L"ELAPSED",dim,caption,DT_RIGHT);
  Fill(dc,{contentL,top+25,contentR,top+26},line);
  for (int j=0;j<rows && offset+j<count;++j) {
    const auto& e=snapshot[offset+j];
    const int y=top+26+24*j;
    swprintf_s(text,L"%02u:%02u:%02u",e.time.wHour,e.time.wMinute,e.time.wSecond);
    Label(dc,{contentL,y,contentL+84,y+24},text,dim,mono);
    swprintf_s(text,L"%.150hs",e.name);
    Label(dc,{contentL+92,y,contentR-220,y+24},text,ink,mono);
    Glyph(dc,{contentR-210,y,contentR-194,y+24},e.failed?0xE783:0xE73E,e.failed?red:green,iconsSmall);
    Label(dc,{contentR-186,y,contentR-110,y+24},e.failed?L"Error":L"OK",e.failed?red:green,regular);
    swprintf_s(text,L"%llu ms",e.elapsed);
    Label(dc,{contentR-100,y,contentR,y+24},text,dim,mono,DT_RIGHT);
  }
  if (!count) {
    Glyph(dc,{contentL,top+80,contentR,top+130},0xE81C,faint,icons);
    Label(dc,{contentL,top+130,contentR,top+160},failures?L"No errors in this session":L"Waiting for MCP calls",dim,regular,DT_CENTER);
  }
  if (count>rows) ScrollThumb(dc,width-10,top+26,bodyBottom,offset*24,count*24);
}

// Controls scroll as one list under a fixed heading; the restore action is a heading button.
void Extension(HDC dc) {
  const auto& layout=pages[page];
  const auto& first=layout.sections.front();
  const auto& main=*panels[first.owner];
  const bool grouped=layout.sections.size()>1;
  int right=contentR;
  if (!grouped) {
    if (owners[first.owner].settings) right=HeadButton(dc,right,L"Save settings",0xE74E,Action::Save,first.owner,Look::Secondary);
    if (RestoreControl(main)>=0) right=HeadButton(dc,right,L"Restore",0xE777,Action::Restore,0,Look::Ghost);
  }
  Heading(dc,layout.title.c_str(),grouped?L"Select a section heading to expand or collapse it.":main.description,right);
  if (!ready || values.size()!=layout.controls.size()) {
    Glyph(dc,{contentL,bodyTop+20,contentR,bodyTop+70},0xE909,faint,icons);
    Label(dc,{contentL,bodyTop+70,contentR,bodyTop+100},ready?L"Reading controls\u2026":L"Enter a map to use these controls",dim,regular,DT_CENTER);
    return;
  }
  const int top=grouped?headY+80:bodyTop;
  int folder=-1;
  if (!grouped) {
    RECT pill={contentL,headY+80,contentR,headY+106};
    for(int i=first.first;i<first.end;++i) {
      const auto& c=*layout.controls[i];
      if(c.kind!=ControlKind::Action || wcscmp(c.label,L"Open Folder")) continue;
      folder=i;
      const int left=contentR-TextWidth(dc,c.label,regular)-46;
      ButtonAt(dc,{left,pill.top,contentR,pill.bottom},c.label,Action::Control,i,0,0xE8B7);
      pill.right=left-8;
      break;
    }
    Round(dc,pill,field,8,fieldEdge);
    Glyph(dc,{pill.left+8,pill.top,pill.left+28,pill.bottom},0xE946,accent,iconsSmall);
    Label(dc,{pill.left+34,pill.top,pill.right-10,pill.bottom},first.status.empty()?L"Live preview":first.status.c_str(),ink,regular);
  }
  const int view=bodyBottom-top;
  offset=std::clamp(offset,0,std::max(0,contentHeight-view));
  clipBox={editX,top,width,bodyBottom};
  IntersectClipRect(dc,editX,top,width,bodyBottom);
  int y=top-offset;
  wchar_t value[32];
  for (int index=0;index<int(layout.sections.size());++index) {
    const auto& section=layout.sections[index];
    const auto& p=*panels[section.owner];
    if (grouped) {
      RECT bar={contentL,y,contentR,y+38};
      const bool hot=Push(bar,Action::SectionFold,index);
      Round(dc,bar,hot?selectBg:field,6);
      Glyph(dc,{contentL+6,y,contentL+28,y+38},section.folded?0xE76C:0xE70D,ink,iconsTiny);
      int edge=contentR-5;
      if (owners[section.owner].settings) {
        ButtonAt(dc,{edge-134,y+4,edge,y+34},L"Save settings",Action::Save,section.owner,0,0xE74E);
        edge-=140;
      }
      if (RestoreControl(p)>=0) {
        ButtonAt(dc,{edge-98,y+4,edge,y+34},L"Restore",Action::Restore,index,0,0xE777);
        edge-=104;
      }
      Label(dc,{contentL+32,y,edge,y+38},p.title,white,bold);
      y+=38;
      if (section.folded) { y+=6; continue; }
      Label(dc,{contentL,y+2,contentR,y+26},section.status.empty()?p.description:section.status.c_str(),dim,regular);
      y+=26;
    }
    for (int i=section.first;i<section.end;++i) {
    if (i==folder) continue;
    const auto& c=*layout.controls[i];
    const int current=values[i];
    if (c.kind==ControlKind::Choice) {
      Label(dc,{contentL,y+8,contentR,y+30},c.label,ink,bold);
      constexpr int perRow=4, gap=8, chipW=(contentR-contentL-gap*(perRow-1))/perRow;
      for (int j=0;j<=c.maximum;++j) {
        const int x=contentL+(chipW+gap)*(j%perRow), top=y+34+34*(j/perRow);
        const RECT r={x,top,x+chipW,top+28};
        const bool hot=Push(r,Action::Control,i,j), on=current==j;
        Round(dc,r,on?accent:hot?RGB(60,60,60):field,8,on?accent:fieldEdge);
        Label(dc,{r.left+8,r.top,r.right-8,r.bottom},c.choices[j],on?white:ink,regular,DT_CENTER);
      }
      y+=34+34*(c.maximum/perRow+1)+8;
    } else if (c.kind==ControlKind::Toggle && c.choices) {
      // Paired verb labels opt into a transport button instead of an on/off switch.
      const int w=std::max(TextWidth(dc,c.choices[0],bold),TextWidth(dc,c.choices[1],bold))+68;
      const RECT r={contentL,y+10,contentL+w,y+48};
      const bool hot=Push(r,Action::Control,i,!current);
      Round(dc,r,hot?RGB(214,49,65):RGB(182,32,49),9);
      Round(dc,{contentL+17,y+22,contentL+31,y+36},white,current?3:14);
      Label(dc,{contentL+42,r.top,r.right-10,r.bottom},c.choices[current!=0],white,bold);
      int left=r.right+10;
      while (i+1<section.end && layout.controls[i+1]->kind==ControlKind::Action) {
        const auto& action=*layout.controls[i+1];
        const int rightEdge=left+TextWidth(dc,action.label,regular)+46;
        if(rightEdge>contentR) break;
        ++i;
        RECT box={left,r.top,rightEdge,r.bottom};
        if(current) {
          Round(dc,box,line,6);
          Label(dc,box,action.label,faint,regular,DT_CENTER);
        } else ButtonAt(dc,box,action.label,Action::Control,i,0,left==r.right+10?0x25AD:0xE777);
        left=rightEdge+10;
      }
      y+=58;
    } else if (c.kind==ControlKind::Action) {
      ButtonAt(dc,{contentL,y+8,contentL+TextWidth(dc,c.label,regular)+52,y+36},c.label,Action::Control,i,0,0xE768);
      y+=44;
    } else {
      constexpr int h=44;
      Label(dc,{contentL,y,c.kind==ControlKind::Toggle?contentR-128:trackStart-16,y+h},c.label,ink,regular);
      if (c.kind==ControlKind::Toggle) {
        const RECT knob={contentR-44,y+12,contentR,y+32};
        const bool hot=Push({contentR-120,y+6,contentR,y+38},Action::Control,i,!current);
        Label(dc,{contentR-120,y,contentR-54,y+h},current?L"On":L"Off",current?ink:dim,regular,DT_RIGHT);
        if (current) {
          Round(dc,knob,hot?accentHot:accent,20);
          Round(dc,{knob.right-17,knob.top+3,knob.right-3,knob.bottom-3},white,14);
        } else {
          Round(dc,knob,field,20,hot?ink:RGB(110,110,110));
          Round(dc,{knob.left+3,knob.top+3,knob.left+17,knob.bottom-3},hot?ink:dim,14);
        }
      } else {
        const int thumb=trackStart+MulDiv(current-c.minimum,trackEnd-trackStart,c.maximum-c.minimum);
        const bool hot=Push({trackStart-8,y+8,trackEnd+8,y+36},Action::Control,i,0,true);
        Round(dc,{trackStart,y+20,trackEnd,y+24},thumbBg,4);
        Round(dc,{trackStart,y+20,std::max(trackStart+4,thumb),y+24},accent,4);
        Round(dc,{thumb-7,y+15,thumb+7,y+29},dragging==i||hot?white:ink,14);
        ButtonAt(dc,{contentR-112,y+10,contentR-88,y+34},L"",Action::Control,i,current>c.minimum?current-1:current,0xE738,Look::Ghost);
        if (c.kind==ControlKind::Time) swprintf_s(value,L"%02d:%02d",current/60,current%60);
        else swprintf_s(value,L"%d",current);
        Round(dc,{contentR-84,y+10,contentR-28,y+34},field,6,fieldEdge);
        Label(dc,{contentR-84,y+10,contentR-28,y+34},value,ink,mono,DT_CENTER);
        ButtonAt(dc,{contentR-24,y+10,contentR,y+34},L"",Action::Control,i,current<c.maximum?current+1:current,0xE710,Look::Ghost);
      }
      y+=h;
    }
    Fill(dc,{contentL,y-1,contentR,y},line);
  }
    if(grouped) y+=10;
  }
  contentHeight=y+offset-top;
  if(offset>std::max(0,contentHeight-view)) Redraw();
  SelectClipRgn(dc,nullptr);
  clipBox={0,0,width,height};
  if (contentHeight>view) ScrollThumb(dc,width-10,top,bodyBottom,offset,contentHeight);
}
void Paint(HDC dc) {
  SetBkMode(dc,TRANSPARENT);
  buttons.clear();
  clipBox={0,0,width,height};
  Fill(dc,{editX,titleH,width,height},editor);
  TitleBar(dc);
  Sidebar(dc);
  if (page<0) Activity(dc); else Extension(dc);
}
void Hide() {
  CloseExplorer();
  if(dragging>=0) ReleaseCapture();
  dragging=-1;
  visible=false;
  ShowWindow(palette,SW_HIDE);
}
void Activate(Button button) {
  switch(button.action) {
  case Action::None: return;
  case Action::Hide: Hide(); return;
  case Action::Page: page=button.id; offset=0; values.clear(); refresh=0; break;
  case Action::Control: pending.push_back({pages[page].controls[button.id],button.value}); break;
  case Action::Save: saveRequested=button.id; break;
  case Action::Restore: {
    const auto& layout=pages[page];
    const auto& section=layout.sections[button.id];
    const auto& panel=*panels[section.owner];
    if(section.restoreOne) {
      for(int i=section.first;i<section.end;++i)
        pending.push_back({layout.controls[i],int(layout.controls[i]-panel.controls),section.restoreOne});
    } else pending.push_back({panel.controls+RestoreControl(panel),0});
    break;
  }
  case Action::SectionFold: {
    auto& section=pages[page].sections[button.id];
    section.folded=!section.folded;
    refresh=0;
    break;
  }
  case Action::Fold: {
    const std::string& category=pages[button.id].category;
    if (!expandedCategories.erase(category)) expandedCategories.insert(category);
    break;
  }
  case Action::Pause: paused=!paused; break;
  case Action::Errors: failures=!failures; offset=0; paused=false; seen=~0u; break;
  case Action::Copy: CopyLog(); break;
  case Action::Clear:
    AcquireSRWLockExclusive(&logLock); used=0; ++revision; ReleaseSRWLockExclusive(&logLock);
    snapshot.clear();offset=0;break;
  }
  if(button.action==Action::Page) buttons.clear();
  Redraw();
}
// Topmost first.
int HitPoint(POINT point) {
  for(int i=static_cast<int>(buttons.size())-1;i>=0;--i) if(PtInRect(&buttons[i].box,point)) return i;
  return -1;
}
int Hit(LPARAM pos) { return HitPoint({Logical(short(LOWORD(pos))),Logical(short(HIWORD(pos)))}); }
void Drag(LPARAM pos) {
  const auto& c=*pages[page].controls[dragging];
  const int x=std::clamp(Logical(short(LOWORD(pos))),trackStart,trackEnd);
  const int v=c.minimum+MulDiv(x-trackStart,c.maximum-c.minimum,trackEnd-trackStart);
  if(!pending.empty() && pending.back().control==&c) pending.back().value=v;
  else pending.push_back({&c,v});
}
LRESULT CALLBACK PaletteProc(HWND window,UINT msg,WPARAM wp,LPARAM lp) {
  switch(msg) {
  case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
  case WM_CLOSE: Hide(); return 0;
  case WM_NCHITTEST: {
    POINT p={short(LOWORD(lp)),short(HIWORD(lp))}; ScreenToClient(window,&p);
    const POINT point={Logical(p.x),Logical(p.y)};
    return point.y<titleH && HitPoint(point)<0?HTCAPTION:HTCLIENT;
  }
  case WM_MOUSEMOVE: {
    if(dragging>=0) { Drag(lp); return 0; }
    const int hit=Hit(lp);
    if(hit!=hover) {
      hover=hit; Redraw();
      TRACKMOUSEEVENT track={sizeof(track),TME_LEAVE,window,0}; TrackMouseEvent(&track);
    }
    SetCursor(LoadCursorW(nullptr,MAKEINTRESOURCEW(hit<0?32512:32649)));
    return 0;
  }
  case WM_MOUSELEAVE: hover=-1;Redraw();return 0;
  case WM_LBUTTONDOWN: {
    const int hit=Hit(lp);
    if(hit>=0) {
      const Button& b=buttons[hit];
      if(b.slider) {
        dragging=b.id; SetCapture(window); Drag(lp);
      } else Activate(b);
    }
    return 0;
  }
  case WM_LBUTTONUP:
    if(dragging>=0) { Drag(lp); ReleaseCapture(); }
    return 0;
  case WM_CAPTURECHANGED: dragging=-1;Redraw();return 0;
  case WM_MOUSEWHEEL: {
    POINT p={short(LOWORD(lp)),short(HIWORD(lp))}; ScreenToClient(window,&p);
    const int x=Logical(p.x), notches=GET_WHEEL_DELTA_WPARAM(wp)/WHEEL_DELTA;
    if(x<editX) sideScroll=std::max(0,sideScroll-notches*52);
    else offset=std::max(0,offset-notches*(page<0?3:48));
    Redraw();
    return 0;
  }
  case WM_ERASEBKGND:return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC target=BeginPaint(window,&ps),dc=CreateCompatibleDC(target);
    HBITMAP image=CreateCompatibleBitmap(target,Px(width),Px(height));
    auto old=SelectObject(dc,image);
    SetMapMode(dc,MM_ANISOTROPIC);SetWindowExtEx(dc,width,height,nullptr);SetViewportExtEx(dc,Px(width),Px(height),nullptr);
    Paint(dc);
    SetMapMode(dc,MM_TEXT);
    BitBlt(target,0,0,Px(width),Px(height),dc,0,0,SRCCOPY);
    SelectObject(dc,old);DeleteObject(image);DeleteDC(dc);EndPaint(window,&ps);return 0;
  }
  case WM_DESTROY:
    for(HFONT f:{regular,bold,mono,heading,caption,icons,iconsSmall,iconsTiny}) DeleteObject(f);
    palette=nullptr;visible=false;return 0;
  }
  return DefWindowProcW(window,msg,wp,lp);
}
// Game thread only (WindowProc or an MCP request), after plugin initialisation.
void DiscoverPanels() {
  static bool discovered=false;
  if(discovered) return;
  discovered=true;
  std::string_view lines(hostApi->PluginStatus());
  while(!lines.empty()) {
    const auto end=lines.find('\n');
    const auto line=lines.substr(0,end);
    const auto tab=line.find('\t');
    if(tab!=line.npos) {
      std::string name(line.substr(0,tab));
      if(hostApi->PluginVersion(name.c_str())) {
        HMODULE module=GetModuleHandleA((name+".dll").c_str());
        auto get=module?reinterpret_cast<GetPanel>(GetProcAddress(module,kPanelExport)):nullptr;
        const auto* panel=get?get():nullptr;
        const auto registered=[&](const ExtensionPanel* p) {
          HMODULE dll=nullptr;
          return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(p),&dll) && dll==module;
        };
        if (!panel && !get && module && GetProcAddress(module,"GameControl_GetExtensionV2") &&
            std::none_of(panels.begin(),panels.end(),registered)) {
          // Data-only providers remain discoverable over MCP, without an empty player page.
          static std::deque<std::pair<std::wstring,ExtensionPanel>> entries;
          auto& entry=entries.emplace_back();
          entry.first.assign(name.begin(),name.end());
          entry.second={entry.first.c_str(),L"Explore actions and data",nullptr,0,nullptr};
          panel=&entry.second;
        }
        if(panel && !GameControl_RegisterPanel(panel)) hostApi->Log("%s: invalid panel from %s",kName,name.c_str());
        else if(panel) owners.back()={name,reinterpret_cast<PanelSettings>(GetProcAddress(module,kSettingsExport))};
      }
    }
    if(end==lines.npos) break;
    lines.remove_prefix(end+1);
  }
  // Panels registered directly (MapDebug) are named after the DLL holding their descriptor. The category is read
  // from the installed manifest, so moving a plugin to another category needs no change here.
  for(size_t i=0;i<panels.size();++i) {
    auto& owner=owners[i];
    HMODULE module=nullptr;
    wchar_t path[MAX_PATH];
    if(owner.plugin.empty() &&
       GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(panels[i]),&module) &&
       GetModuleFileNameW(module,path,MAX_PATH)) {
      std::wstring_view file(path);
      file.remove_prefix(file.find_last_of(L'\\')+1);
      file.remove_suffix(file.size()>4?4:0);
      owner.plugin.assign(file.begin(),file.end());
    }
    owner.category=PluginCategory(owner.plugin);
    owner.panel=panels[i];
    owner.bindings=Bind(owner);
    owner.version=hostApi->PluginVersion(owner.plugin.c_str());
    if(!owner.version) owner.version="";
    module=GetModuleHandleA((owner.plugin+".dll").c_str());
    if(module) {
      auto get=reinterpret_cast<GetExtensionV2>(GetProcAddress(module,"GameControl_GetExtensionV2"));
      if(get) owner.api=get();
      owner.settings=reinterpret_cast<PanelSettings>(GetProcAddress(module,kSettingsExport));
    }
  }
  // Optional page metadata is read once. A registry-backed panel can route individual
  // controls through the registering DLL and restore just the previews in that section.
  for(unsigned i=0;i<owners.size();++i) {
    const auto& owner=owners[i];
    const auto& panel=*owner.panel;
    auto module=GetModuleHandleA((owner.plugin+".dll").c_str());
    using Route=const char* (*)(unsigned);
    using Reset=void (*)(unsigned);
    using Title=const wchar_t* (*)();
    auto route=reinterpret_cast<Route>(GetProcAddress(module,"GameControl_ControlOwnerV1"));
    auto reset=reinterpret_cast<Reset>(GetProcAddress(module,"GameControl_RestoreControlV1"));
    const int restore=RestoreControl(panel);
    for(int j=0;j<int(panel.count);++j) {
      if(j==restore) continue;
      auto source=module;
      if(route && reset) {
        if(const char* name=route(j)) source=GetModuleHandleA((std::string(name)+".dll").c_str());
      }
      auto title=source?reinterpret_cast<Title>(GetProcAddress(source,"GameControl_PageV1")):nullptr;
      std::wstring name=title?title():panel.title;
      auto category=owner.category;
      auto slash=name.find(L'/');
      if(slash!=name.npos) {
        category.assign(name.begin(),name.begin()+slash);
        name.erase(0,slash+1);
      }
      auto found=std::find_if(pages.begin(),pages.end(),[&](const Page& p){return p.category==category && p.title==name;});
      auto& target=found==pages.end()?pages.emplace_back(Page{category,name}):*found;
      for(auto& binding:owners[i].bindings) if(binding.control==panel.controls+j) binding.page=target.title;
      const int start=int(target.controls.size());
      if(target.sections.empty() || target.sections.back().owner!=i)
        target.sections.push_back({i,start,start,false,{},reset});
      target.controls.push_back(panel.controls+j);
      ++target.sections.back().end;
    }
  }
  std::sort(pages.begin(),pages.end(),[](const Page& a,const Page& b) {
    return a.category!=b.category?a.category<b.category:a.title<b.title;
  });
}
void Toggle(HWND owner) {
  if(visible) {Hide();return;}
  if(!palette) {
    WNDCLASSW cls={};cls.lpfnWndProc=PaletteProc;cls.lpszClassName=L"RoGameControlPanel";
    cls.hInstance=GetModuleHandleW(L"GameControl.dll");
    if(!RegisterClassW(&cls) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) {hostApi->Log("%s: panel class unavailable",kName);return;}
    RECT r;GetWindowRect(owner,&r);
    MONITORINFO info={sizeof(info)};GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&info);
    HDC dc=GetDC(owner);dpi=GetDeviceCaps(dc,LOGPIXELSY);ReleaseDC(owner,dc);
    const RECT& work=info.rcWork;
    dpi=std::min({dpi,int(96*(work.right-work.left)/width),int(96*(work.bottom-work.top)/height)});
    const int x=std::clamp<int>(r.right-Px(width+24),work.left,work.right-Px(width));
    const int y=std::clamp<int>(r.top+Px(60),work.top,work.bottom-Px(height));
    palette=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,cls.lpszClassName,L"GameControl",WS_POPUP,x,y,Px(width),Px(height),owner,nullptr,cls.hInstance,nullptr);
    if(!palette) {hostApi->Log("%s: panel creation failed (%lu)",kName,GetLastError());return;}
    const auto font=[](int weight,const wchar_t* family,int size) {
      return CreateFontW(-size,0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,family);
    };
    regular=font(FW_NORMAL,L"Segoe UI",13);bold=font(FW_SEMIBOLD,L"Segoe UI",13);mono=font(FW_NORMAL,L"Consolas",13);
    heading=font(FW_SEMIBOLD,L"Segoe UI",22);caption=font(FW_BOLD,L"Segoe UI",11);
    icons=font(FW_NORMAL,L"Segoe MDL2 Assets",20);iconsSmall=font(FW_NORMAL,L"Segoe MDL2 Assets",14);
    iconsTiny=font(FW_NORMAL,L"Segoe MDL2 Assets",10);
    snapshot.reserve(capacity);
    DiscoverPanels();
  }
  visible=true;refresh=0;
  CaptureLog();ShowWindow(palette,SW_SHOWNOACTIVATE);Redraw();
}
LRESULT CALLBACK Intercept(HWND window,UINT msg,WPARAM wp,LPARAM lp) {
  if(window==hWnd && wp==VK_PAUSE && (msg==WM_KEYDOWN || msg==WM_KEYUP) &&
     !((GetKeyState(VK_CONTROL)|GetKeyState(VK_SHIFT)|GetKeyState(VK_MENU))&0x8000)) {
    if(msg==WM_KEYDOWN && !(lp&(1L<<30))) Toggle(window);
    return 0;
  }
  return nextProc(window,msg,wp,lp);
}
} // namespace

bool InstallPanel(const RoHostApi* host) {
  hostApi=host;
  return ro::Hook(host,&WindowProc,&Intercept,nextProc,kName);
}
void LogAction(const char* tool,bool failed,ULONGLONG elapsed) {
  SYSTEMTIME now;GetLocalTime(&now);
  AcquireSRWLockExclusive(&logLock);
  logRing[head]={now,tool,elapsed,failed};head=(head+1)%capacity;
  used=std::min(capacity,used+1);++revision;
  ReleaseSRWLockExclusive(&logLock);
}
extern "C" GAMECONTROL_API bool GameControl_PanelVisible(const ExtensionPanel* p) {
  if(!visible || page<0) return false;
  for(const auto& section:pages[page].sections)
    if(!section.folded && panels[section.owner]==p) return true;
  return false;
}
extern "C" GAMECONTROL_API bool GameControl_ShowPanel(const ExtensionPanel* p) {
  if(!hostApi || !hWnd) return false;
  DiscoverPanels();
  for(int i=0;i<int(pages.size());++i) {
    for(auto& section:pages[i].sections) {
      if(panels[section.owner]!=p) continue;
      if(!visible) Toggle(hWnd);
      if(!palette) return false;
      expandedCategories.insert(pages[i].category);
      section.folded=false;
      Activate({{},Action::Page,i,0});
      SetWindowPos(palette,HWND_TOP,0,0,0,0,SWP_NOACTIVATE|SWP_NOMOVE|SWP_NOSIZE|SWP_SHOWWINDOW);
      return true;
    }
  }
  return false;
}
extern "C" GAMECONTROL_API bool GameControl_RegisterPanel(const ExtensionPanel* p) {
  if(!p || !p->title || !p->description || (p->count && !p->controls)) return false;
  for(auto existing:panels) if(!wcscmp(existing->title,p->title)) return false;
  for(unsigned i=0;i<p->count;++i) {
    const auto& c=p->controls[i];
    if(!c.label || !c.apply || (c.kind!=ControlKind::Action && !c.read) || c.minimum>c.maximum) return false;
    if(c.kind==ControlKind::Toggle && c.choices && (!c.choices[0] || !c.choices[1])) return false;
    if(c.kind==ControlKind::Range && c.minimum==c.maximum) return false;
    if(c.kind==ControlKind::Time && (c.minimum!=0 || c.maximum!=1439)) return false;
    if(c.kind==ControlKind::Choice) {
      if(!c.choices || c.minimum!=0 || c.maximum>20) return false;
      for(int j=0;j<=c.maximum;++j) if(!c.choices[j]) return false;
    }
  }
  // Registered directly (MapDebug's model): no plugin settings to keep.
  panels.push_back(p);owners.push_back({});return true;
}
namespace {
// Game thread. Takes the panel's current values from its owner and writes them.
std::string Save(unsigned index) {
  const auto& owner=owners[index];
  if(!owner.settings) throw std::invalid_argument("This panel has no settings to keep.");
  const Json values=Json::parse(owner.settings(false));
  SaveSettings(owner.plugin,values);
  owner.settings(true);
  return std::to_string(values.size())+(values.size()==1?" setting saved":" settings saved");
}
}
const std::vector<Provider>& Providers() {
  DiscoverPanels();
  return owners;
}
std::string SaveProvider(const Provider& provider) { return Save(unsigned(&provider-owners.data())); }
void UpdatePanel(CGameMode* game,ULONGLONG now) {
  UpdateExplorer(game);
  if(!visible && pending.empty() && saveRequested<0) return;
  if(game) for(const auto& change:pending) {
    if(change.restore) change.restore(change.value);
    else change.control->apply(*game,change.value);
  }
  if(!pending.empty()) {pending.clear();refresh=0;}
  if(saveRequested>=0 && !game) {saveRequested=-1;notice=L"Enter a map to save";noticeUntil=now+2500;Redraw();}
  if(saveRequested>=0) {
    const int id=saveRequested;
    saveRequested=-1;
    try { const std::string done=Save(unsigned(id)); notice=std::wstring(done.begin(),done.end()); }
    catch(const std::exception& error) { hostApi->Log("%s: save failed: %s",kName,error.what()); notice=L"Save failed; see RoPluginHost.log"; }
    noticeUntil=now+2500;refresh=0;Redraw();
  }
  if(!visible || now<refresh) return;
  refresh=now+100;
  if(!notice.empty() && now>=noticeUntil) {notice.clear();Redraw();}
  if(page<0) {CaptureLog();return;}
  bool changed=ready!=(game!=nullptr);
  ready=game!=nullptr;
  auto& layout=pages[page];
  if(ready) {
    changed|=values.size()!=layout.controls.size();
    values.resize(layout.controls.size());
    for(auto& section:layout.sections) {
      if(section.folded) continue;
      for(int i=section.first;i<section.end;++i) {
        const auto& c=*layout.controls[i];
        const int v=c.read?c.read(*game):0;
        changed|=values[i]!=v; values[i]=v;
      }
      const auto& panel=*panels[section.owner];
      wchar_t text[256]={};
      if(section.restoreOne) wcscpy_s(text,L"Session preview. Use /graphics to save changes.");
      else if(panel.status) panel.status(*game,text,static_cast<unsigned>(std::size(text)));
      if(section.status!=text) {section.status=text;changed=true;}
    }
  }
  if(changed) Redraw();
}
} // namespace gamecontrol
