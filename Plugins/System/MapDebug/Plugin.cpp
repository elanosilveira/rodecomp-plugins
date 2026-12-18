// GameControl dispatches inspection on the game thread. DrawFadeIn adds one
// projected, depth-independent inspection mesh after the world, only when requested.
// The Scene Inspector (3D models: hierarchy, inspector, boxes and axes) lives in ModelDebug.cpp and is drawn from
// the same detour.
#include "ModelDebug.h"
#include "RoPlugin.h"
#include "ExtensionApi.h"
#include "GraphicsCoreApi.h"
#include "../../Graphics/SmoothTerrain/SmoothTerrainApi.h"
#include "Client/Mode/CGameMode.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Mode/ModeMessage.h"
#include "Contents/Camera/Camera.h"
#include "Contents/Ground/GroundGeometry.h"
#include "Contents/Models/ModelActor.h"
#include "Contents/World/World.h"
#include "Contents/World/WorldModelLoading.h"
#include "Resource/World/TerrainResource.h"
#include "Resource/World/WorldResource.h"
#include "Resource/ResourceMgr.h"
#include "Network/TextEncoding.h"
#include "Render/Primitives/RenderQueues.h"
#include "Render/Renderer.h"
#include "Render/Textures/Texture.h"
#include "Render/Textures/TextureCache.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
using J = jsoncons::ojson;
constexpr auto obj = jsoncons::json_object_arg;
constexpr auto arr = jsoncons::json_array_arg;
constexpr char kName[] = "MapDebug";
constexpr const char* layers[] = {"off", "height", "slope", "water", "texture", "collision", "subdivision", "sun", "lightmap"};
enum Layer { Off, Height, Slope, Water, Texture, Collision, Subdivision, Sun, Lightmap };
struct Overlay {
  Layer layer = Off;
  int x = 0, y = 0, radius = 5;
  bool follow = true;
  std::string map;
} overlay;

// GRF paths and RSW records use Korean asset names even on Western clients.
std::string Text(const std::string& value) { return ToUtf8(value, 949); }
template<size_t N> std::string Name(const char (&value)[N]) { return Text(std::string(value, strnlen(value,N))); }
template<class T, size_t N> J Array(const T (&v)[N]) {
  J a(arr);
  for (auto x : v) a.push_back(x);
  return a;
}
J Vec(const vector3d& p) { return J(arr,{p.x,p.y,p.z}); }
int Number(const J& args, const char* key, int fallback, int limit) {
  if (!args.contains(key)) return fallback;
  const auto value = args.at(key).as<uint64_t>();
  if (value > static_cast<uint64_t>(limit)) throw std::invalid_argument(std::string(key)+" exceeds "+std::to_string(limit));
  return static_cast<int>(value);
}
struct Area {
  int x,y,r;
  Area(CGameMode& mode, const J& args, int radius, int limit) {
    auto& terrain = *mode.scene->terrain;
    if (args.contains("x") != args.contains("y")) throw std::invalid_argument("Specify both x and y, or neither.");
    if (args.contains("x")) {
      x = Number(args,"x",0,terrain.width-1); y = Number(args,"y",0,terrain.height-1);
    } else if (args.get_value_or<bool>("cursor",false)) {
      if (!mode.PickScreenTerrain(x,y)) throw std::invalid_argument("Cursor is not over terrain.");
    } else mode.PlayerCell(&x,&y);
    if (!terrain.CellAt(x,y) || x/2>=mode.scene->ground->width || y/2>=mode.scene->ground->height)
      throw std::invalid_argument("Outside the walk or ground grid.");
    r = Number(args,"radius",radius,limit);
  }
};
J Image(const CTexture* t) {
  if (!t) return J::null();
  return J(obj,{{"name",Name(t->m_name)},{"width",t->m_width},{"height",t->m_height},
                {"storage_width",t->m_textureWidth},{"storage_height",t->m_textureHeight}});
}
struct Face {
  float x,y,z;
  explicit Face(const GroundQuad& q, int triangle) {
    const auto* v=q.vertices;
    const float step=v[1].position[0]-v[0].position[0];
    x=v[triangle?3:1].position[1]-v[triangle?2:0].position[1];
    z=v[triangle?3:2].position[1]-v[triangle?1:0].position[1];
    y=-step;
    const float inv=1.0f/std::sqrt(x*x+y*y+z*z);
    x*=inv; y*=inv; z*=inv;
  }
  float dot(const float* sun) const { return x*sun[0]+y*sun[1]+z*sun[2]; }
};
J Surface(const GroundQuad* q) {
  if (!q) return J::null();
  J vertices(arr);
  for (const auto& v:q->vertices) vertices.push_back(J(obj,{{"xyz",Array(v.position)}, {"uv",J(arr,{v.u,v.v})},
    {"light_uv",J(arr,{v.lightU,v.lightV})},{"argb",v.color}}));
  J result(obj,{{"material",q->materialId},{"argb",q->color},{"texture",Image(q->texture)},
                {"atlas",Image(q->lightmapTexture)},{"vertices",std::move(vertices)}});
  if (q->lightmap) {
    J colors(arr);
    for (auto c:q->lightmap->cornerColors) colors.push_back(c.argb);
    result.insert_or_assign("lightmap",J(obj,{{"color",Array(q->lightmap->color)},{"corners",std::move(colors)}}));
  }
  return result;
}
J Cell(CWorld& world,int x,int y,bool detail,const float* sun) {
  const auto& g=*world.ground;
  const auto& c=g.cells[y*g.width+x];
  const auto* patch=TerrainFor(c.top);
  const int n=patch?patch->divisions:1;
  const float level=g.WaterLevel(x,y);
  J result(obj,{{"column",x},{"row",y},{"walk_x",2*x},{"walk_y",2*y},{"heights",Array(c.heights)},
    {"water_y",level},{"divisions",c.top?n:0},{"rgb",Array(c.color)},
    {"texture",c.top && c.top->texture?Name(c.top->texture->m_name):std::string()}});
  if (c.top) {
    const Face face(*c.top,0);
    result.insert_or_assign("slope_degrees",std::acos(std::clamp(-face.y,0.f,1.f))*57.29578f);
    result.insert_or_assign("sun_dot",face.dot(sun));
    result.insert_or_assign("material",c.top->materialId);
  }
  J walk(arr);
  for(int j=0;j<4;++j) {
    const int a=2*x+(j&1), b=2*y+(j>>1);
    if (const auto* t=world.terrain->CellAt(a,b)) {
      J item(obj,{{"type",t->type},{"walkable",world.terrain->Walkable(a,b)}});
      if(detail) item.insert_or_assign("heights",Array(t->heights));
      walk.push_back(std::move(item));
    }
  }
  result.insert_or_assign("walk",std::move(walk));
  result.insert_or_assign("has_east_wall",c.side1!=nullptr);
  result.insert_or_assign("has_south_wall",c.side2!=nullptr);
  if(!detail) return result;
  result.insert_or_assign("top",Surface(c.top));
  result.insert_or_assign("east_wall",Surface(c.side1));
  result.insert_or_assign("south_wall",Surface(c.side2));
  if(c.top) {
    J heights(arr),faces(arr);
    for(int r=0;r<=n;++r) {
      J line(arr);
      for(int col=0;col<=n;++col) {
        const auto& q=patch?patch->parts[std::min(n-1,r)*n+std::min(n-1,col)]:*c.top;
        line.push_back(q.vertices[(col==n)+2*(r==n)].position[1]);
        if(col<n && r<n) for(int j=0;j<2;++j) {
          const Face f(q,j); faces.push_back(J(arr,{f.x,f.y,f.z,f.dot(sun)}));
        }
      }
      heights.push_back(std::move(line));
    }
    result.insert_or_assign("rendered_heights",std::move(heights));
    result.insert_or_assign("normals_and_sun_dot",std::move(faces));
  }
  return result;
}
J Query(CGameMode& game,std::string_view name,const J& args) {
  if (!game.scene || !game.scene->ground || !game.scene->terrain) throw std::runtime_error("Map unavailable.");
  auto& world=*game.scene;
  auto& g=*world.ground;
  if(name=="textures") {
    std::set<const CTexture*> textures;
    modeldebug::CollectTextures(game,textures);
    textures.insert(g.waterTexture);
    for(int i=0;i<g.width*g.height;++i) {
      const auto& cell=g.cells[i];
      for(const GroundQuad* face:{cell.top,cell.side1,cell.side2}) if(face) {
        textures.insert(face->texture);
        textures.insert(face->lightmapTexture);
      }
    }
    J rows(arr);
    for(const auto* texture:textures) if(texture) rows.push_back(Image(texture));
    return rows;
  }
  if(name=="bounds") {
    J rows(arr);
    for(int i=0;i<int(world.models.size());++i) if(const auto* m=world.models[i])
      rows.push_back(J(obj,{{"index",i},{"xyz",Vec(m->position)},{"min",Array(m->minimum)},
        {"max",Array(m->maximum)},{"occluded",bool(m->occluded)},{"enabled",bool(m->enabled)}}));
    return rows;
  }
  if(name=="overlay") {
    const auto layer=args.at("layer").as<std::string>();
    const auto it=std::find(std::begin(layers),std::end(layers),layer);
    if(it==std::end(layers)) throw std::invalid_argument("Unknown map overlay layer.");
    Area a(game,args,5,12);
    overlay={static_cast<Layer>(it-layers),a.x,a.y,a.r,!args.contains("x"),game.MapName()};
    return J(obj,{{"layer",layer},{"x",a.x},{"y",a.y},{"follow",overlay.follow},{"radius",a.r},
      {"legend","Yellow centre; height relative to water, slope and sun: blue low to red high; water: blue submerged, tan dry; collision: green walkable, red blocked; subdivision: gray native, green 2, orange 4, purple 8; texture: name hash; lightmap: baked RGB."}});
  }
  if(name=="terrain") {
    const bool detail=args.get_value_or<bool>("detail",true);
    Area a(game,args,0,detail?2:8);
    float sun[3]; enhanced::GraphicsCore_SunTowards(sun,-0.55f);
    J cells(arr);
    for(int y=std::max(0,a.y/2-a.r);y<=std::min(g.height-1,a.y/2+a.r);++y)
      for(int x=std::max(0,a.x/2-a.r);x<=std::min(g.width-1,a.x/2+a.r);++x)
        cells.push_back(Cell(world,x,y,detail,sun));
    return cells;
  }
  if(name!="status" && name!="sounds" && name!="effects" && name!="placements")
    return modeldebug::Query(game,name,args);
  const auto* file=reinterpret_cast<const char*>(game.SendMsg(MM_QUERYRSWNAME,0,0,0,0));
  auto* res=file?static_cast<C3dWorldRes*>(ResourceMgr::Instance().Load(file)):nullptr;
  if(name!="status") {
    if(!res) throw std::runtime_error("Map resource unavailable.");
    J rows(arr);
    if(name=="placements") {
      for(const auto* m:res->models) rows.push_back(J(obj,{{"file",Name(m->model)},{"name",Name(m->name)},
        {"node",Name(m->node)},{"xyz",Vec(m->position)},{"rotation",Vec(m->rotation)},{"scale",Vec(m->scale)},
        {"animation",m->animation},{"speed",m->animationSpeed},{"flag",m->flag}}));
    } else if(name=="sounds") {
      for(const auto* s:res->sounds) rows.push_back(J(obj,{{"file",Name(s->file)},{"name",Name(s->name)},
        {"xyz",Array(s->position)},{"volume",s->volume},{"range",s->range},{"cycle",s->cycle},{"width",s->width},{"height",s->height}}));
    } else {
      for(const auto* e:res->effects) rows.push_back(J(obj,{{"name",Name(e->name)},{"id",e->id},
        {"xyz",Vec(e->position)},{"delay",e->delay},{"parameters",Array(e->parameters)}}));
    }
    return rows;
  }
  float sun[3]; enhanced::GraphicsCore_SunTowards(sun,-0.55f);
  const auto& sky=enhanced::GraphicsCore_SkyLook();
  int x=overlay.x,y=overlay.y;
  if(overlay.follow) game.PlayerCell(&x,&y);
  J result(obj,{{"map",Text(game.MapName())},{"x",x},{"y",y},{"ground_width",g.width},{"ground_height",g.height},
    {"walk_width",world.terrain->width},{"walk_height",world.terrain->height},{"cell_size",g.cellSize},
    {"coordinates","x,y are walk cells. Ground column=x/2, row=y/2. World Y increases down. Corners: (0,0),(1,0),(0,1),(1,1). Faces row-major, two per quad; sun_dot is geometric, not shadow visibility."},
    {"ambient",Vec(g_worldAmbient)},{"diffuse",Vec(g_worldDiffuse)},{"map_light",Vec(g_worldLightDirection)},
    {"towards_sun",Array(sun)},{"night",enhanced::GraphicsCore_SkyNight()},{"sky",Array(sky.sky)},{"sun",Array(sky.sun)},
    {"water_type",g.waterType},{"water_texture",Image(g.waterTexture)},{"water_partitioned",g.waterPartitioned},
    {"wave_height",g.waterHeight},{"animation",g.waterAnimation},{"pitch",g.waterPitch},{"phase",g.waterPhase},
    {"models",world.models.size()},{"actors",world.actors.size()},{"items",world.items.size()},{"pending",world.pending},
    {"fog",world.backgroundFog},{"overlay",layers[overlay.layer]},{"radius",overlay.radius},{"follow",overlay.follow},
    {"inspector",modeldebug::Query(game,name,args)}});
  if(res) {
    result.insert_or_assign("rsw",Text(file));
    result.insert_or_assign("ground",Text(res->groundName));
    result.insert_or_assign("terrain",Text(res->terrainName));
    result.insert_or_assign("latitude",res->latitude);
    result.insert_or_assign("longitude",res->longitude);
  }
  return result;
}
const char* Invoke(CGameMode& game,const char* name,const char* args,bool* success) {
  static std::string reply;
  reply.clear();
  try { Query(game,name,J::parse(args)).dump(reply); *success=true; }
  catch(const std::exception& e) { reply=e.what(); *success=false; }
  return reply.c_str();
}
const char* Status(CGameMode& game) {
  bool success;
  const char* result=Invoke(game,"status","{}",&success);
  return success?result:R"({"available":false})";
}
constexpr gamecontrol::Operation datasets[]={
  {"terrain","Ground cells around player, cursor or walk x,y. Includes collision, water, lighting, texture, walls, actual tessellation and normals.",
   {{"x","integer","Walk column",true},{"y","integer","Walk row",true},{"cursor","boolean","Pick under cursor instead of player",true},
    {"radius","integer","Ground cells each way: 0-2 detailed, 0-8 compact",true},{"detail","boolean","Include UVs, walls, lightmaps, mesh and normals (default true)",true}},Invoke,
   "column,row,walk_x,walk_y,heights,water_y,divisions,rgb,texture,slope_degrees,sun_dot,material,walk,has_east_wall,has_south_wall,top,east_wall,south_wall,rendered_heights,normals_and_sun_dot"},
  {"models","Live hierarchy in world coordinates. Supply index for transform, bounds, renderer, nodes, meshes and textures without changing selection.",
   {{"index","integer","Scene model index",true}},Invoke,"index,name,file,position,x,y,z,version,selected,hovered"},
  {"placements","Original RSW model records, including unloaded placements.",{},Invoke,"file,name,node,xyz,rotation,scale,animation,speed,flag"},
  {"bounds","Live world bounds by scene model index.",{},Invoke,"index,xyz,min,max,occluded,enabled"},
  {"textures","Distinct live model, terrain, lightmap and water textures.",{},Invoke,"name,width,height,storage_width,storage_height"},
  {"sounds","RSW sound emitters.",{},Invoke,"file,name,xyz,volume,range,cycle,width,height"},
  {"effects","RSW effects.",{},Invoke,"name,id,xyz,delay,parameters"}
};
constexpr gamecontrol::Operation actions[]={
  {"overlay","Show a projected terrain heatmap. Follow the player unless x,y supplied.",
   {{"layer","string","off, height, slope, water, texture, collision, subdivision, sun or lightmap"},{"x","integer","Walk column",true},
    {"y","integer","Walk row",true},{"radius","integer","Ground cells each way, 0-12",true}},Invoke,nullptr},
  {"select_model","Select a scene model or clear selection.",{{"index","signed","Scene model index or -1 to clear"}},Invoke,nullptr},
  {"pick_model","Select the smallest projected model box containing a viewport pixel.",
   {{"x","integer","Viewport pixel x"},{"y","integer","Viewport pixel y"}},Invoke,nullptr},
  {"preview_texture","Preview a selected model texture in Scene Inspector.",
   {{"index","signed","texture_index from the model's detail sections, or -1 to close"}},Invoke,nullptr},
  {"gizmos","Configure model gizmos independently of the Scene Inspector window.",
   {{"show","boolean","Show or hide Scene Inspector",true},{"boxes","string","off, selected, nearby or all",true},
    {"labels","boolean","Draw model indices",true},{"vertices","boolean","Mark selected model vertices",true},
    {"faces","boolean","Draw selected model triangle edges",true},{"hierarchy_scroll","integer","First visible hierarchy row (zero-based)",true}},Invoke,nullptr}
};
constexpr gamecontrol::ExtensionV2 extension{actions,unsigned(std::size(actions)),datasets,unsigned(std::size(datasets)),Status};

constexpr const wchar_t* layerNames[] = {L"Off", L"Height", L"Slope", L"Water", L"Texture", L"Collision", L"Subdivision", L"Sun", L"Lightmap"};
static_assert(std::size(layerNames) == std::size(layers));
const gamecontrol::PanelControl controls[] = {
  {L"Terrain overlay", gamecontrol::ControlKind::Choice, layerNames, 0, int(std::size(layers))-1,
   [](CGameMode&) { return int(overlay.layer); }, [](CGameMode& game, int value) {
     if (overlay.map != game.mapName) { overlay = {}; overlay.map = game.MapName(); }
     overlay.layer = static_cast<Layer>(value);
   }},
  {L"Radius in ground cells", gamecontrol::ControlKind::Range, nullptr, 0, 12,
   [](CGameMode&) { return overlay.radius; }, [](CGameMode& game, int value) {
     overlay.radius = value; overlay.map = game.MapName();
   }},
  {L"Follow player", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
   [](CGameMode&) { return int(overlay.follow); }, [](CGameMode& game, int value) {
     overlay.map = game.MapName(); overlay.follow = value != 0;
     if (!overlay.follow) game.PlayerCell(&overlay.x, &overlay.y);
   }},
  {L"Reset overlay", gamecontrol::ControlKind::Action, nullptr, 0, 0, nullptr,
   [](CGameMode&, int) { overlay = {}; }},
  {L"Scene Inspector (3D models)", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
   [](CGameMode&) { return int(modeldebug::Shown()); }, [](CGameMode&, int value) { modeldebug::Show(value != 0); }},
  {L"Model boxes", gamecontrol::ControlKind::Choice, modeldebug::kBoxNames, 0, 3,
   [](CGameMode&) { return modeldebug::Boxes(); }, [](CGameMode&, int value) { modeldebug::SetBoxes(value); }},
  {L"Model labels", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
   [](CGameMode&) { return int(modeldebug::Labels()); }, [](CGameMode&, int value) { modeldebug::SetLabels(value != 0); }},
  {L"Selected model vertices", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
   [](CGameMode&) { return int(modeldebug::Vertices()); }, [](CGameMode&, int value) { modeldebug::SetVertices(value != 0); }},
  {L"Selected model faces (wireframe)", gamecontrol::ControlKind::Toggle, nullptr, 0, 1,
   [](CGameMode&) { return int(modeldebug::Faces()); }, [](CGameMode&, int value) { modeldebug::SetFaces(value != 0); }},
};
const gamecontrol::ExtensionPanel panel = {
  L"MapDebug", L"Inspect terrain, lighting and 3D models. Yellow marks the selected walk cell.", controls, unsigned(std::size(controls)),
  [](CGameMode& game, wchar_t* text, unsigned size) {
    int x = overlay.x, y = overlay.y;
    if (overlay.follow) game.PlayerCell(&x, &y);
    constexpr const wchar_t* hints[] = {L"Choose a layer to start", L"Blue low / red high", L"Blue flat / red steep",
      L"Blue submerged / tan dry", L"One colour per texture", L"Green walkable / red blocked", L"Grey native / green 2 / orange 4 / purple 8",
      L"Blue shaded / red facing sun", L"Baked RGB"};
    swprintf_s(text, size, L"%d, %d    |    %s", x, y, hints[overlay.layer]);
  }
};

// One indexed draw like DebugTools' FPS counter. Each GND tile contains four walk cells.
void (CMode::*original)();
struct Hook : CMode {
  void Draw() {
    (this->*original)();
    auto* game=g_modeMgr.GetGameMode();
    if(!game || game!=static_cast<CMode*>(this) || !game->scene || !game->scene->ground || !game->scene->terrain || !game->camera) return;
    modeldebug::Frame(*game);
    static bool held=false;
    const bool down=(GetAsyncKeyState(VK_F8)&GetAsyncKeyState(VK_CONTROL)&GetAsyncKeyState(VK_SHIFT)&0x8000)!=0;
    if(down && !held) {
      DWORD pid=0; GetWindowThreadProcessId(GetForegroundWindow(),&pid);
      if(pid==GetCurrentProcessId()) overlay={static_cast<Layer>((overlay.layer+1)%std::size(layers)),0,0,5,true,game->MapName()};
    }
    held=down;
    if(!overlay.map.empty() && overlay.map!=game->mapName) { overlay={}; return; }
    if(overlay.layer==Off) return;
    auto& g=*game->scene->ground;
    int cx=overlay.x,cy=overlay.y;
    if(overlay.follow) game->PlayerCell(&cx,&cy);
    static RenderVertex vertices[25*25*4*4];
    static uint16_t indices[25*25*4*6];
    int count=0;
    float sun[3]; enhanced::GraphicsCore_SunTowards(sun,-0.55f);
    for(int y=std::max(0,cy/2-overlay.radius);y<=std::min(g.height-1,cy/2+overlay.radius);++y)
      for(int x=std::max(0,cx/2-overlay.radius);x<=std::min(g.width-1,cx/2+overlay.radius);++x) {
        const auto& cell=g.cells[y*g.width+x];
        if(!cell.top) continue;
        const auto* patch=TerrainFor(cell.top);
        const int n=patch?patch->divisions:1;
        for(int j=0;j<4;++j) {
          const int a=x*2+(j&1), b=y*2+(j>>1);
          const auto& q=patch?patch->parts[(j>>1)*(n-1)*n+(j&1)*(n-1)]:*cell.top;
          const Face f(q,j==3);
          const float elevation=g.WaterLevel(x,y)-q.vertices[j].position[1];
          const auto ramp=[](float v){const unsigned t=unsigned(std::clamp(v,0.f,1.f)*255);return (t<<16)|0x006000u|(255-t);};
          unsigned color=0;
          switch(overlay.layer) {
          case Height: color=ramp(.5f+elevation/(g.cellSize*2));break;
          case Slope: color=ramp(1.0f-f.y*f.y);break;
          case Sun: color=ramp(f.dot(sun));break;
          case Water: color=elevation<0?0x148cff:0xe6b857;break;
          case Subdivision: color=n==8?0xb54dff:n==4?0xff8222:n==2?0x34dd72:0x888888;break;
          case Collision: color=game->scene->terrain->Walkable(a,b)?0x22db66:0xff3040;break;
          case Lightmap: color=(cell.color[0]<<16)|(cell.color[1]<<8)|cell.color[2];break;
          case Texture:
            if(cell.top->texture) for(unsigned char c:cell.top->texture->m_name) {
              if(!c) break;
              color=(color^c)*16777619u;
            }
            color&=0xffffff; break;
          default: break;
          }
          if(a==cx && b==cy) color=0xffff00;
          auto* dst=vertices+count*4;
          bool visible=true;
          for(int k=0;k<4;++k) {
            float p[3];
            const int u=(j&1)+(k&1),v=(j>>1)+(k>>1);
            if(patch) {
              const auto& part=patch->parts[std::min(v*n/2,n-1)*n+std::min(u*n/2,n-1)];
              std::copy_n(part.vertices[(u==2)+2*(v==2)].position,3,p);
            } else {
              const auto* src=cell.top->vertices;
              const int lo=u+v>2?3:0;
              const float s=lo?1-v*.5f:u*.5f,t=lo?1-u*.5f:v*.5f;
              for(int axis=0;axis<3;++axis) p[axis]=(1-s-t)*src[lo].position[axis]+s*src[1].position[axis]+t*src[2].position[axis];
            }
            g_renderer->Project(p,game->camera->frame.view.values,dst[k]);
            if(!(dst[k].rhw>0 && dst[k].z>0 && dst[k].z<1)) {visible=false;break;}
          }
          if(!visible) continue;
          for(int k=0;k<4;++k) {
            const float px=dst[k].x*.97f+dst[3-k].x*.03f, py=dst[k].y*.97f+dst[3-k].y*.03f;
            dst[k]={px,py,.000001f,.999999f,{0x99000000u|color},0xff000000u,0,0};
          }
          constexpr int order[]={0,1,2,2,1,3};
          for(int k=0;k<6;++k) indices[count*6+k]=static_cast<uint16_t>(count*4+order[k]);
          ++count;
        }
      }
    if(!count) return;
    auto* cmd=g_renderer->AcquireCommand();
    cmd->vertices=vertices;cmd->indices=indices;cmd->vertexCount=count*4;cmd->indexCount=count*6;
    cmd->texture=g_texMgr.Default();
    g_renderer->noDepthCustomBlendQueue.push_back({1.f,cmd});
  }
};
}
RO_PLUGIN_EXPORT const gamecontrol::ExtensionV2* GameControl_GetExtensionV2() { return &extension; }
RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return modeldebug::Install(host) &&
         ro::Hook(host,&CMode::DrawFadeIn,&Hook::Draw,original,kName) &&
         gamecontrol::GameControl_RegisterPanel(&panel);
}
