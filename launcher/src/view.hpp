#pragma once
#include "input.hpp"
#include "linux.hpp"
#include "render.hpp"
#include "../assets/font-metrics.h"
#include <array>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <tuple>

namespace claw {
class View {
public:
    View(Renderer& renderer, const std::filesystem::path& root);
    View(const View&)=delete;
    View& operator=(const View&)=delete;
    void draw(const Model&, const Layout&, const Hardware&, const std::vector<Game>&,
              const std::string& error,const PanelModel* panel=nullptr,const PanelEdit* edit=nullptr);
    void capture(const std::filesystem::path&);
    std::size_t text_count() const { return text_.size(); }
    std::size_t cache_bytes() const;
    bool has_artwork() const { return artwork_!=nullptr; }
private:
    struct Text { std::vector<const ClawFontGlyph*> glyphs; float width=0; std::uint64_t used=0; };
    Renderer& renderer_;
    std::map<std::string,Text> text_;
    std::unique_ptr<Texture> font_,icons_,status_,browser_icons_,artwork_;
    std::string artwork_path_;
    using ArtworkStamp=std::tuple<dev_t,ino_t,off_t,time_t,long,time_t,long>;
    std::optional<ArtworkStamp> artwork_stamp_;
    std::chrono::steady_clock::time_point artwork_retry_{};
    std::uint64_t frame_=0;
    Page last_page_=Page::Error;
    float measure(const std::string&,int size) const;
    std::string fit(std::string value, int size, int width, bool ellipsis=true);
    std::vector<std::string> lines(const std::string&, int size, int width, int count);
    void text(const std::string&, int size, float x, float y, float width,
              Color color, int line_count=1, bool centered=false);
    void panel(const Rect&, bool selected=false, bool danger=false);
    void line(float x1,float y1,float x2,float y2,Color color);
    void icon(int index,const Rect&,bool selected);
    void controller(const Rect&);
    void battery(const Layout&,const std::string&);
    void native_panel(const Layout&,const PanelModel&);
    void editor(const Layout&,const PanelEdit&);
    std::unique_ptr<Texture> image(const std::filesystem::path&,int max_size,ScaleMode);
    void selected_art(const std::string&);
};
} // namespace claw
