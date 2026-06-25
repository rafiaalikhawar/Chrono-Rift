


#include <SFML/Graphics.hpp>   /* NO Audio.hpp — intentionally omitted */
#include <cmath>
#include <ctime>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>
#include <unistd.h>


/*
  CONSTANTS
*/
static const unsigned WIN_W      = 1120;
static const unsigned WIN_H      = 700;


/*
  COLOUR PALETTE
 */
static const sf::Color COL_VOID     {  6,   4,   8, 255};
static const sf::Color COL_OBSIDIAN { 14,   8,  12, 255};
static const sf::Color COL_CRIMSON  {178,  18,  28, 255};
static const sf::Color COL_BLOOD    {120,   8,  16, 255};
static const sf::Color COL_EMBER    {220,  80,  30, 255};
static const sf::Color COL_GOLD     {200, 160,  60, 255};
static const sf::Color COL_ASH      {140, 120, 130, 255};
static const sf::Color COL_GHOST    {220, 210, 215, 255};
static const sf::Color COL_TRANS    {  0,   0,   0,   0};


/*
  HELPERS
*/
static sf::Color lerp_color(sf::Color a, sf::Color b, float t) {
   auto lc = [](sf::Uint8 x, sf::Uint8 y, float tt) -> sf::Uint8 {
       return static_cast<sf::Uint8>(x + (y - x) * tt);
   };
   return {lc(a.r,b.r,t), lc(a.g,b.g,t), lc(a.b,b.b,t), lc(a.a,b.a,t)};
}


static float pulse(float t, float freq = 1.f) {
   return 0.5f + 0.5f * std::sin(t * freq * 6.2832f);
}


/*
  PARTICLE SYSTEM
*/
struct Particle {
   sf::Vector2f pos, vel;
   float        life, maxLife, size;
   sf::Color    col;
};


struct ParticleSystem {
   std::vector<Particle> pts;
   sf::VertexArray       va{sf::Triangles};


   void emit(float x, float y) {
       Particle p;
       p.pos   = {x, y};
       float ang = (rand()%1000)/1000.f * 6.28f;
       float spd = 0.15f + (rand()%100)/100.f * 0.6f;
       p.vel   = {std::cos(ang)*spd, std::sin(ang)*spd - 0.4f};
       p.life  = p.maxLife = 1.8f + (rand()%100)/100.f * 2.f;
       p.size  = 1.5f + (rand()%100)/100.f * 3.f;
       p.col   = (rand()%2) ? COL_CRIMSON : COL_EMBER;
       pts.push_back(p);
   }


   void update(float dt) {
       for (auto& p : pts) { p.life -= dt; p.pos += p.vel; p.vel.y -= 0.002f; }
       pts.erase(std::remove_if(pts.begin(), pts.end(),
                 [](const Particle& p){ return p.life <= 0; }), pts.end());
   }


   void draw(sf::RenderTarget& rt) {
       va.clear();
       for (auto& p : pts) {
           float t = p.life/p.maxLife, sz = p.size*t;
           sf::Color c = p.col; c.a = (sf::Uint8)(t*200);
           sf::Vector2f cp = p.pos;
           va.append({cp+sf::Vector2f{-sz, 0},   c});
           va.append({cp+sf::Vector2f{ sz, 0},   c});
           va.append({cp+sf::Vector2f{  0,-sz*2},{c.r,c.g,c.b,0}});
       }
       rt.draw(va);
   }
};


/* 
  SCANLINE OVERLAY
*/
static sf::VertexArray build_scanlines(unsigned w, unsigned h) {
   sf::VertexArray va(sf::Lines);
   for (unsigned y = 0; y < h; y += 4) {
       va.append({{0.f,     (float)y}, {0,0,0,28}});
       va.append({{(float)w,(float)y}, {0,0,0,28}});
   }
   return va;
}


/* 
  CORNER BRACKET DECORATION
 */
static sf::VertexArray build_corners(float cx,float cy,float hw,float hh) {
   sf::VertexArray va(sf::Lines);
   sf::Color c = COL_BLOOD;
   float lx=cx-hw, rx=cx+hw, ty=cy-hh, by=cy+hh, e=18.f;
   va.append({{lx-e,ty},c}); va.append({{lx+40,ty},c});
   va.append({{lx,ty-e},c}); va.append({{lx,ty+40},c});
   va.append({{rx+e,ty},c}); va.append({{rx-40,ty},c});
   va.append({{rx,ty-e},c}); va.append({{rx,ty+40},c});
   va.append({{lx-e,by},c}); va.append({{lx+40,by},c});
   va.append({{lx,by+e},c}); va.append({{lx,by-40},c});
   va.append({{rx+e,by},c}); va.append({{rx-40,by},c});
   va.append({{rx,by+e},c}); va.append({{rx,by-40},c});
   return va;
}


/*
  BUTTON
*/
struct Button {
   sf::RectangleShape bg, border;
   sf::Text           label, sublabel;
   float              hoverT = 0.f;
   bool contains(sf::Vector2f p) const {
       return bg.getGlobalBounds().contains(p);
   }
};


/*
  FONT LOADER
*/
struct Fonts {
   sf::Font cinzel, rajdhani;
   bool     hasCinzel=false, hasRajdhani=false;
   void load() {
       hasCinzel   = cinzel.loadFromFile("assets/fonts/cinzel.ttf");
       hasRajdhani = rajdhani.loadFromFile("assets/fonts/rajdhani.ttf");
   }
   const sf::Font& display() const {
       if (hasCinzel) {
           return cinzel;
       }
       if (hasRajdhani) {
           return rajdhani;
       }
       static sf::Font f;
       return f;
   }
   const sf::Font& body() const {
       if (hasRajdhani) {
           return rajdhani;
       }
       if (hasCinzel) {
           return cinzel;
       }
       static sf::Font f;
       return f;
   }
};


/*
  MAIN
*/
int main() {
   srand(static_cast<unsigned>(time(nullptr)));


   sf::RenderWindow win(sf::VideoMode(WIN_W, WIN_H),
                        "Chrono Rift — Main Menu",
                        sf::Style::Titlebar | sf::Style::Close);
   win.setFramerateLimit(60);


   Fonts F; F.load();


   /* ── background ── */
   sf::VertexArray bgQuad(sf::Quads, 4);
   bgQuad[0] = {{0,     0    }, COL_VOID};
   bgQuad[1] = {{WIN_W, 0    }, {10,4,6,255}};
   bgQuad[2] = {{WIN_W, WIN_H}, {18,6,10,255}};
   bgQuad[3] = {{0,     WIN_H}, COL_VOID};


   sf::VertexArray scanlines = build_scanlines(WIN_W, WIN_H);


   /* ── hex grid ── */
   sf::VertexArray hexGrid(sf::Lines);
   {
       float hs=48.f, dx=hs*1.732f, dy=hs*1.5f;
       for (float row=-1; row*dy<WIN_H+dy; row++)
           for (float col=-1; col*dx<WIN_W+dx; col++) {
               float cx=col*dx+((int)row%2)*dx*0.5f, cy=row*dy;
               for (int e=0;e<6;e++){
                   float a1=e*60.f*3.14159f/180.f, a2=(e+1)*60.f*3.14159f/180.f;
                   sf::Color hc={55,12,15,16};
                   hexGrid.append({{cx+hs*std::cos(a1),cy+hs*std::sin(a1)},hc});
                   hexGrid.append({{cx+hs*std::cos(a2),cy+hs*std::sin(a2)},hc});
               }
           }
   }


   /* ── blood splats ── */
   auto mkS=[](float x,float y,float w,float h,float a,sf::Color c){
       sf::RectangleShape r({w,h}); r.setOrigin(w/2,h/2);
       r.setPosition(x,y); r.setRotation(a); r.setFillColor(c); return r;
   };
   std::vector<sf::RectangleShape> splats={
       mkS( 60, 80,120,3,-22,{120,10,15,55}), mkS(100,100,80,2,15,{100,10,15,38}),
       mkS(1200,90,140,3, 18,{120,10,15,55}), mkS(1230,110,70,2,-12,{100,10,15,38}),
       mkS( 50,720,160,2, -8,{120,10,15,48}), mkS(1220,700,140,3,10,{120,10,15,48}),
   };


   /* ── title ── */
   sf::Text titleText; titleText.setFont(F.display());
   titleText.setString("CHRONO RIFT"); titleText.setCharacterSize(94);
   titleText.setLetterSpacing(0.22f); titleText.setStyle(sf::Text::Bold);
   titleText.setFillColor(COL_GHOST);
   { auto b=titleText.getLocalBounds();
     titleText.setOrigin(b.left+b.width/2,b.top+b.height/2);
     titleText.setPosition(WIN_W/2.f,130.f); }


   sf::Text titleGlow=titleText; titleGlow.setFillColor({178,18,28,70});


   sf::RectangleShape tLine({520.f,2.f});
   tLine.setFillColor(COL_CRIMSON); tLine.setOrigin(260.f,1.f);
   tLine.setPosition(WIN_W/2.f,192.f);


   sf::RectangleShape tLineG({260.f,1.f});
   tLineG.setFillColor(COL_GOLD); tLineG.setOrigin(130.f,0.f);
   tLineG.setPosition(WIN_W/2.f,195.f);


   /* ── subtitle ── */
   sf::Text sub; sub.setFont(F.body());
   sub.setString("A  T A C T I C A L  T U R N - B A S E D  C O M B A T  S I M U L A T O R");
   sub.setCharacterSize(16); sub.setLetterSpacing(1.5f); sub.setFillColor(COL_ASH);
   { auto b=sub.getLocalBounds(); sub.setOrigin(b.left+b.width/2,b.top+b.height/2);
     sub.setPosition(WIN_W/2.f,222.f); }


   /* ── select heading ── */
   sf::Text selHead; selHead.setFont(F.display());
   selHead.setString("SELECT PARTY SIZE"); selHead.setCharacterSize(26);
   selHead.setLetterSpacing(0.18f); selHead.setFillColor(COL_GOLD);
   { auto b=selHead.getLocalBounds(); selHead.setOrigin(b.left+b.width/2,b.top+b.height/2);
     selHead.setPosition(WIN_W/2.f,292.f); }


   /* ── buttons ── */
   const char* lbls[4]={"SOLO","DUO","TRIO","QUAD"};
   const char* subs2[4]={"1 Player","2 Players","3 Players","4 Players"};
   float btnW=220.f,btnH=130.f,gap=20.f;
   float totalW=4*btnW+3*gap, startX=WIN_W/2.f-totalW/2.f, btnY=342.f;


   Button buttons[4]; sf::Text numIcons[4];
   for (int i=0;i<4;i++) {
       float x=startX+i*(btnW+gap); Button& b=buttons[i];
       b.bg.setSize({btnW,btnH}); b.bg.setFillColor(COL_OBSIDIAN); b.bg.setPosition(x,btnY);
       b.border.setSize({btnW,btnH}); b.border.setFillColor(COL_TRANS);
       b.border.setOutlineThickness(1.5f); b.border.setOutlineColor(COL_BLOOD);
       b.border.setPosition(x,btnY);


       b.label.setFont(F.display()); b.label.setString(lbls[i]);
       b.label.setCharacterSize(28); b.label.setStyle(sf::Text::Bold);
       b.label.setFillColor(COL_GHOST);
       { auto lb=b.label.getLocalBounds();
         b.label.setOrigin(lb.left+lb.width/2,lb.top+lb.height/2);
         b.label.setPosition(x+btnW/2,btnY+50.f); }


       b.sublabel.setFont(F.body()); b.sublabel.setString(subs2[i]);
       b.sublabel.setCharacterSize(18); b.sublabel.setFillColor(COL_ASH);
       { auto lb=b.sublabel.getLocalBounds();
         b.sublabel.setOrigin(lb.left+lb.width/2,lb.top+lb.height/2);
         b.sublabel.setPosition(x+btnW/2,btnY+88.f); }


       numIcons[i].setFont(F.display()); numIcons[i].setString(std::to_string(i+1));
       numIcons[i].setCharacterSize(52); numIcons[i].setStyle(sf::Text::Bold);
       numIcons[i].setFillColor({178,18,28,55});
       { auto lb=numIcons[i].getLocalBounds();
         numIcons[i].setOrigin(lb.left+lb.width/2,lb.top+lb.height/2);
         numIcons[i].setPosition(x+btnW/2,btnY+55.f); }
   }


   sf::VertexArray corners=build_corners(WIN_W/2.f,btnY+btnH/2.f,
                                         totalW/2.f+28.f,btnH/2.f+28.f);


   /* ── hud text ── */
   auto mkTxt=[&](const std::string& s,unsigned sz,sf::Color col,float y,
                  const sf::Font& font, float ls=0.f) {
       sf::Text t; t.setFont(font); t.setString(s); t.setCharacterSize(sz);
       t.setFillColor(col); if(ls>0.f) t.setLetterSpacing(ls);
       auto b=t.getLocalBounds(); t.setOrigin(b.left+b.width/2,b.top+b.height/2);
       t.setPosition(WIN_W/2.f,y); return t;
   };
   sf::Text instr  = mkTxt("CLICK A CARD TO BEGIN  |  M MULTIPLAYER  |  P PVP  |  ESC TO QUIT",
                           14,{100,80,85,190},512.f,F.body(),1.8f);
   sf::Text modeTxt = mkTxt("BONUS LOCAL MULTIPLAYER: OFF",
                           14,COL_GOLD,488.f,F.body(),1.1f);
   sf::Text creds  = mkTxt("Syed Ahmed Haroon  (24i-0772)          Rafia Ali  (24i-0722)",
                           15,{100,80,85,150},572.f,F.body(),0.8f);
   sf::Text course = mkTxt("CS 2006 · Operating Systems · Spring 2026 · FAST-NUCES",
                           13,{70,55,60,130},597.f,F.body(),0.6f);


   sf::RectangleShape sep({700.f,1.f});
   sep.setFillColor({80,20,25,110}); sep.setOrigin(350.f,0.f);
   sep.setPosition(WIN_W/2.f,542.f);


   /* ── particles / clock ── */
   ParticleSystem particles;
   sf::Clock clock; float totalTime=0.f; int chosen=-1;
   bool multiplayer = false;
   bool pvp = false;


   /*
      MAIN LOOP
   */
   while (win.isOpen() && chosen<0) {
       float dt=clock.restart().asSeconds(); totalTime+=dt;


       sf::Event ev;
       while (win.pollEvent(ev)) {
           if (ev.type==sf::Event::Closed) { win.close(); return 0; }
           if (ev.type==sf::Event::KeyPressed) {
               if (ev.key.code==sf::Keyboard::Escape) { win.close(); return 0; }
               if (ev.key.code==sf::Keyboard::M) multiplayer = !multiplayer;
               if (ev.key.code==sf::Keyboard::P) {
                   pvp = !pvp;
                   if (pvp) multiplayer = true;
               }
           }
           if (ev.type==sf::Event::MouseButtonReleased &&
               ev.mouseButton.button==sf::Mouse::Left) {
               sf::Vector2f mp((float)ev.mouseButton.x,(float)ev.mouseButton.y);
               for (int i=0;i<4;i++) if(buttons[i].contains(mp)){chosen=i+1;break;}
           }
       }


       sf::Vector2f mouse=win.mapPixelToCoords(sf::Mouse::getPosition(win));
       for (int i=0;i<4;i++) {
           Button& b=buttons[i]; bool hov=b.contains(mouse);
           b.hoverT+=((hov?1.f:0.f)-b.hoverT)*std::min(1.f,dt*8.f);
           b.bg.setFillColor(lerp_color(COL_OBSIDIAN,{35,8,12,255},b.hoverT));
           b.border.setOutlineColor(lerp_color(COL_BLOOD,COL_CRIMSON,b.hoverT));
           b.border.setOutlineThickness(1.5f+b.hoverT);
           b.label.setFillColor(lerp_color(COL_GHOST,sf::Color::White,b.hoverT));
           numIcons[i].setFillColor({178,18,28,(sf::Uint8)(55+(int)(b.hoverT*145))});
       }


       if (rand()%3==0) particles.emit(startX+(float)(rand()%(int)totalW),btnY-8.f);
       particles.update(dt);


       float p=pulse(totalTime,0.4f);
       titleText.setFillColor(lerp_color(COL_GHOST,sf::Color::White,p*0.28f));
       tLine.setFillColor(lerp_color(COL_BLOOD,COL_CRIMSON,p));
       if (pvp) {
           modeTxt.setString("BONUS PVP: ON  (LOCAL P1 VS LOCAL P2)");
       } else {
           modeTxt.setString(multiplayer
               ? "BONUS LOCAL MULTIPLAYER: ON  (2 HIP WINDOWS)"
               : "BONUS LOCAL MULTIPLAYER: OFF");
       }
       { auto b=modeTxt.getLocalBounds();
         modeTxt.setOrigin(b.left+b.width/2,b.top+b.height/2);
         modeTxt.setPosition(WIN_W/2.f,488.f); }


       win.clear(COL_VOID);
       win.draw(bgQuad); win.draw(hexGrid);
       for (auto& s:splats) win.draw(s);
       for (int g=3;g>=1;g--) {
           sf::Text t=titleGlow;
           t.setFillColor({178,18,28,(sf::Uint8)(16*g)});
           float sc=1.f+g*0.006f; t.setScale(sc,sc); win.draw(t);
       }
       win.draw(titleText); win.draw(tLine); win.draw(tLineG);
       win.draw(sub); win.draw(selHead); win.draw(corners);
       for (int i=0;i<4;i++){
           win.draw(buttons[i].bg); win.draw(numIcons[i]);
           win.draw(buttons[i].border); win.draw(buttons[i].label);
           win.draw(buttons[i].sublabel);
       }
       particles.draw(win);
       win.draw(modeTxt);
       win.draw(scanlines); win.draw(instr); win.draw(sep);
       win.draw(creds); win.draw(course);
       win.display();
   }


   if (chosen>=1 && chosen<=4) {
       int party = (multiplayer && chosen < 2) ? 2 : chosen;
       char partyArg[16];
       snprintf(partyArg, sizeof(partyArg), "%d", party);
       win.close();
       if (pvp) {
           execl("./arbiterr","./arbiterr","--party",partyArg,"--pvp",(char*)nullptr);
       } else if (multiplayer) {
           execl("./arbiterr","./arbiterr","--party",partyArg,"--multiplayer",(char*)nullptr);
       } else {
           execl("./arbiterr","./arbiterr","--party",partyArg,(char*)nullptr);
       }
       perror("execl ./arbiterr"); return 1;
   }
   return 0;
}




