#pragma once
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <vector>

namespace claw {
class Window;
struct Color { std::uint8_t r = 0, g = 0, b = 0, a = 255; };
struct FRect { float x = 0, y = 0, w = 0, h = 0; };
// 8-bit RGBA, rows top to bottom.
struct Image {
    int w = 0, h = 0;
    std::vector<std::uint8_t> pixels;
    bool empty() const {
        return w <= 0 || h <= 0 ||
               static_cast<std::size_t>(w) > std::numeric_limits<std::size_t>::max() / 4 / static_cast<std::size_t>(h) ||
               pixels.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4;
    }
    bool pixel(int x, int y, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b, std::uint8_t& a) const;
};
// PNG through libpng; AVIF (the game covers) through libavif, loaded on first use as
// SDL_image did, so Home never maps the AV1 decoders. Empty on failure.
Image load_image(const std::filesystem::path& path);
bool save_png(const std::filesystem::path& path, const Image& image);
Image scale_image(const Image& image, int width, int height);  // bilinear, like SDL's LINEAR blit

enum class ScaleMode { Nearest, Linear };
class Texture {
public:
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    int width() const { return image_.w; }
    int height() const { return image_.h; }
    void color_mod(std::uint8_t r, std::uint8_t g, std::uint8_t b) { mod_.r = r; mod_.g = g; mod_.b = b; }
    void alpha_mod(std::uint8_t a) { mod_.a = a; }
private:
    friend class Renderer;
    Texture() = default;
    Image image_;
    ScaleMode mode_ = ScaleMode::Linear;
    Color mod_{255, 255, 255, 255};
};

// The few SDL_Renderer calls the view used, drawn by the CPU into the window's shared-memory
// buffer: no GPU driver is loaded at all. Solid and textured quads with colour and alpha
// modulation, sampled and blended as GLES2 did (pixel centres, CLAMP_TO_EDGE bilinear or
// nearest, SRC_ALPHA/ONE_MINUS_SRC_ALPHA). A logical canvas is stretched over the whole output
// (SDL_LOGICAL_PRESENTATION_STRETCH). Textures always blend; solid fills only after set_blend(true).
class Renderer {
public:
    explicit Renderer(Window& window);
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    const char* name() const { return "software"; }
    void set_logical(int width, int height) { logical_w_ = width; logical_h_ = height; }
    bool output_size(int& width, int& height) const;
    void set_color(Color color) { color_ = color; }
    void set_blend(bool blend) { blend_ = blend; }
    void clear();
    void fill(const FRect* rect);  // nullptr: the whole canvas
    void outline(const FRect& rect);
    void line(float x1, float y1, float x2, float y2);
    std::unique_ptr<Texture> texture(const Image& image, ScaleMode mode);
    void draw(const Texture& texture, const FRect* source, const FRect* target);
    Image read_pixels();  // what has been drawn so far, before present()
    void present();
    void to_window(float x, float y, float& window_x, float& window_y) const;
    void from_window(float window_x, float window_y, float& x, float& y) const;
private:
    struct Target { std::uint32_t* pixels = nullptr; int width = 0, height = 0, stride = 0; };
    Target& target();
    bool cover(const FRect& rect, int& x0, int& y0, int& x1, int& y1);  // output pixels whose centre is inside
    void plot(std::uint32_t& pixel) const;
    float logical_w() const;
    float logical_h() const;
    Window& window_;
    Target target_;
    int logical_w_ = 0, logical_h_ = 0;
    Color color_;
    bool blend_ = false;
    std::vector<int> first_, second_, weight_;  // draw(): source columns per output column
};
} // namespace claw
