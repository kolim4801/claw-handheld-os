#include "render.hpp"
#include "window.hpp"
#include <avif/avif.h>
#include <png.h>
#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unistd.h>

namespace claw {
namespace {
// A cover or atlas larger than this is skipped like an undecodable one.
constexpr std::size_t max_pixels=std::size_t(1)<<24;
void quiet(png_structp,png_const_charp) {}
void fail(png_structp png,png_const_charp) { png_longjmp(png,1); }
// Keep libpng's jump targets inside frames with only plain C data.
bool png_header(std::FILE* file,png_structp png,png_infop info) {
    if(setjmp(png_jmpbuf(png))) return false;
    png_init_io(png,file); png_read_info(png,info);
    // Palette, tRNS, grey and 16-bit input all become 8-bit RGBA; no gamma is applied.
    png_set_expand(png); png_set_strip_16(png); png_set_gray_to_rgb(png);
    png_set_add_alpha(png,0xff,PNG_FILLER_AFTER); png_set_interlace_handling(png);
    png_read_update_info(png,info);
    return true;
}
bool png_pixels(png_structp png,png_bytepp rows) {
    if(setjmp(png_jmpbuf(png))) return false;
    png_read_image(png,rows);
    png_read_end(png,nullptr);
    return true;
}
Image load_png(std::FILE* file) {
    png_structp png=png_create_read_struct(PNG_LIBPNG_VER_STRING,nullptr,fail,quiet);
    if(!png) return {};
    constexpr png_uint_32 max_dim=16384;
    png_set_user_limits(png,max_dim,max_dim);
    png_set_chunk_cache_max(png,16);
    png_set_chunk_malloc_max(png,65536);
    png_infop info=png_create_info_struct(png);
    struct Cleanup {
        png_structp png;
        png_infop info;
        ~Cleanup() { png_destroy_read_struct(&png,&info,nullptr); }
    } cleanup{png,info};
    if(!info || !png_header(file,png,info)) return {};
    const int width=static_cast<int>(png_get_image_width(png,info)),height=static_cast<int>(png_get_image_height(png,info));
    if(width<=0 || height<=0 || static_cast<std::size_t>(width)>max_pixels/height ||
       png_get_rowbytes(png,info)!=static_cast<png_size_t>(width)*4) return {};
    Image image;
    image.pixels.resize(static_cast<std::size_t>(width)*height*4);
    std::vector<png_bytep> rows(height);
    for(int y=0;y<height;++y) rows[y]=image.pixels.data()+static_cast<std::size_t>(y)*width*4;
    if(!png_pixels(png,rows.data())) return {};
    image.w=width; image.h=height;
    return image;
}

struct Avif {
    decltype(&avifDecoderCreate) create=nullptr;
    decltype(&avifDecoderDestroy) destroy=nullptr;
    decltype(&avifDecoderSetIOFile) file=nullptr;
    decltype(&avifDecoderParse) parse=nullptr;
    decltype(&avifDecoderNextImage) next=nullptr;
    decltype(&avifRGBImageSetDefaults) defaults=nullptr;
    decltype(&avifRGBImageAllocatePixels) allocate=nullptr;
    decltype(&avifRGBImageFreePixels) release=nullptr;
    decltype(&avifImageYUVToRGB) convert=nullptr;
};
const Avif* avif() {
    static const Avif loaded=[] {
        Avif result;
        // libavif's release major and ELF ABI major are numbered separately.
#if (AVIF_VERSION_MAJOR == 1 && AVIF_VERSION_MINOR <= 4) || AVIF_VERSION_MAJOR == 16
        void* library=dlopen("libavif.so.16",RTLD_NOW|RTLD_LOCAL);
#elif AVIF_VERSION_MAJOR == 0 && AVIF_VERSION_MINOR == 11
        void* library=dlopen("libavif.so.15",RTLD_NOW|RTLD_LOCAL);
#else
        void* library=nullptr;  // Unknown ABI: skip AVIF covers.
#endif
        if(!library) return result;
        auto symbol=[&](auto& target,const char* name) { target=reinterpret_cast<std::remove_reference_t<decltype(target)>>(dlsym(library,name)); };
        symbol(result.create,"avifDecoderCreate"); symbol(result.destroy,"avifDecoderDestroy");
        symbol(result.file,"avifDecoderSetIOFile"); symbol(result.parse,"avifDecoderParse");
        symbol(result.next,"avifDecoderNextImage"); symbol(result.defaults,"avifRGBImageSetDefaults");
        symbol(result.allocate,"avifRGBImageAllocatePixels"); symbol(result.release,"avifRGBImageFreePixels");
        symbol(result.convert,"avifImageYUVToRGB");
        return result;
    }();
    return loaded.create && loaded.destroy && loaded.file && loaded.parse && loaded.next && loaded.defaults &&
        loaded.allocate && loaded.release && loaded.convert?&loaded:nullptr;
}
Image load_avif(const std::filesystem::path& path) {
    Image image;
    const Avif* library=avif();
    if(!library) return image;
    std::unique_ptr<avifDecoder,decltype(library->destroy)> decoder(library->create(),library->destroy);
    if(!decoder) return image;
    decoder->strictFlags=AVIF_STRICT_DISABLED;  // as permissive as SDL_image
    const auto within_bounds=[](const avifImage* frame) {
        return frame && frame->width && frame->height && frame->width<=max_pixels/frame->height;
    };
    if(library->file(decoder.get(),path.c_str())==AVIF_RESULT_OK && library->parse(decoder.get())==AVIF_RESULT_OK &&
       within_bounds(decoder->image) && library->next(decoder.get())==AVIF_RESULT_OK && within_bounds(decoder->image)) {
        avifRGBImage rgb{}; library->defaults(&rgb,decoder->image);
        std::unique_ptr<avifRGBImage,decltype(library->release)> pixels(&rgb,library->release);
        rgb.format=AVIF_RGB_FORMAT_RGBA; rgb.depth=8;
#if AVIF_VERSION_MAJOR >= 1
        const bool allocated=library->allocate(&rgb)==AVIF_RESULT_OK;
#else
        library->allocate(&rgb);
        const bool allocated=rgb.pixels!=nullptr;
#endif
        if(allocated) {
            if(library->convert(decoder->image,&rgb)==AVIF_RESULT_OK) {
                image.w=static_cast<int>(rgb.width); image.h=static_cast<int>(rgb.height);
                image.pixels.resize(static_cast<std::size_t>(image.w)*image.h*4);
                for(int y=0;y<image.h;++y) std::memcpy(image.pixels.data()+static_cast<std::size_t>(y)*image.w*4,rgb.pixels+static_cast<std::size_t>(y)*rgb.rowBytes,static_cast<std::size_t>(image.w)*4);
            }
        }
    }
    return image;
}
} // namespace

bool Image::pixel(int x,int y,std::uint8_t& r,std::uint8_t& g,std::uint8_t& b,std::uint8_t& a) const {
    if(empty() || x<0 || y<0 || x>=w || y>=h) return false;
    const auto* p=pixels.data()+(static_cast<std::size_t>(y)*w+x)*4;
    r=p[0]; g=p[1]; b=p[2]; a=p[3];
    return true;
}
Image load_image(const std::filesystem::path& path) {
    struct FileCloser { void operator()(std::FILE* f) const { std::fclose(f); } };
    std::unique_ptr<std::FILE,FileCloser> file(std::fopen(path.c_str(),"rb"));
    if(!file) return {};
    unsigned char signature[8]{};
    if(std::fread(signature,1,8,file.get())==8 && png_sig_cmp(signature,0,8)==0) {
        std::rewind(file.get());
        return load_png(file.get());
    }
    file.reset();
    return load_avif(path);
}
static bool write_png(std::FILE* file,const Image& image) {
    png_structp png=png_create_write_struct(PNG_LIBPNG_VER_STRING,nullptr,fail,quiet);
    if(!png) return false;
    png_infop info=png_create_info_struct(png);
    if(!info) { png_destroy_write_struct(&png,nullptr); return false; }
    if(setjmp(png_jmpbuf(png))) { png_destroy_write_struct(&png,&info); return false; }
    png_init_io(png,file);
    png_set_IHDR(png,info,image.w,image.h,8,PNG_COLOR_TYPE_RGBA,PNG_INTERLACE_NONE,PNG_COMPRESSION_TYPE_DEFAULT,PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png,info);
    for(int y=0;y<image.h;++y) png_write_row(png,image.pixels.data()+static_cast<std::size_t>(y)*image.w*4);
    png_write_end(png,nullptr);
    png_destroy_write_struct(&png,&info);
    return true;
}
bool save_png(const std::filesystem::path& path,const Image& image) {
    if(image.empty()) return false;
    auto temp=(path.parent_path()/".claw-png.XXXXXX").string();
    const int fd=mkostemp(temp.data(),O_CLOEXEC);
    if(fd<0) return false;
    std::FILE* file=fdopen(fd,"wb");
    if(!file) { close(fd); unlink(temp.c_str()); return false; }
    const bool written=write_png(file,image) && std::fflush(file)==0 && !std::ferror(file);
    if(std::fclose(file)==0 && written && std::rename(temp.c_str(),path.c_str())==0) return true;
    unlink(temp.c_str());
    return false;
}
Image scale_image(const Image& source,int width,int height) {
    if(source.empty() || width<=0 || height<=0 ||
       static_cast<std::size_t>(width)>std::numeric_limits<std::size_t>::max()/4/static_cast<std::size_t>(height)) return {};
    Image result; result.w=width; result.h=height;
    result.pixels.resize(static_cast<std::size_t>(width)*height*4);
    const double sx=static_cast<double>(source.w)/width,sy=static_cast<double>(source.h)/height;
    for(int y=0;y<height;++y) {
        const double fy=std::max(0.0,(y+.5)*sy-.5);
        const int y0=std::clamp(static_cast<int>(fy),0,source.h-1),y1=std::min(y0+1,source.h-1);
        const double wy=fy-y0;
        for(int x=0;x<width;++x) {
            const double fx=std::max(0.0,(x+.5)*sx-.5);
            const int x0=std::clamp(static_cast<int>(fx),0,source.w-1),x1=std::min(x0+1,source.w-1);
            const double wx=fx-x0;
            double rgb[3]{},alpha=0;
            const auto accumulate=[&](int px,int py,double weight) {
                const auto* p=source.pixels.data()+(static_cast<std::size_t>(py)*source.w+px)*4;
                const double a=p[3]*weight;
                alpha+=a;
                for(int c=0;c<3;++c) rgb[c]+=p[c]*a;
            };
            accumulate(x0,y0,(1-wx)*(1-wy)); accumulate(x1,y0,wx*(1-wy));
            accumulate(x0,y1,(1-wx)*wy);     accumulate(x1,y1,wx*wy);
            auto* out=result.pixels.data()+(static_cast<std::size_t>(y)*width+x)*4;
            for(int c=0;c<3;++c) out[c]=alpha>0?static_cast<std::uint8_t>(std::lround(rgb[c]/alpha)):0;
            out[3]=static_cast<std::uint8_t>(std::lround(alpha));
        }
    }
    return result;
}

namespace {
inline std::uint32_t pack(int r,int g,int b) {
    return static_cast<std::uint32_t>(r)<<16|static_cast<std::uint32_t>(g)<<8|static_cast<std::uint32_t>(b);
}
// SRC_ALPHA/ONE_MINUS_SRC_ALPHA on 8-bit channels; the buffer is XRGB8888.
inline std::uint32_t blend(std::uint32_t dst,int r,int g,int b,int a) {
    const int keep=255-a;
    return pack((r*a+static_cast<int>(dst>>16&255)*keep+127)/255,(g*a+static_cast<int>(dst>>8&255)*keep+127)/255,
        (b*a+static_cast<int>(dst&255)*keep+127)/255);
}
} // namespace

Renderer::Renderer(Window& window):window_(window) {}
bool Renderer::output_size(int& width,int& height) const { window_.size(width,height); return width>0 && height>0; }
float Renderer::logical_w() const { int w=0,h=0; output_size(w,h); return static_cast<float>(logical_w_>0?logical_w_:w); }
float Renderer::logical_h() const { int w=0,h=0; output_size(w,h); return static_cast<float>(logical_h_>0?logical_h_:h); }
Renderer::Target& Renderer::target() {
    if(!target_.pixels) { const auto canvas=window_.canvas(); target_={canvas.pixels,canvas.width,canvas.height,canvas.stride}; }
    return target_;
}
static bool draw_scale(int width,int height,float logical_w,float logical_h,float& sx,float& sy) {
    if(width<=0 || height<=0 || !(logical_w>0 && logical_h>0)) return false;
    sx=width/logical_w; sy=height/logical_h;
    return sx>0 && sy>0 && std::isfinite(sx) && std::isfinite(sy);
}
bool Renderer::cover(const FRect& r,int& x0,int& y0,int& x1,int& y1) {
    const auto& t=target();
    float sx,sy;
    if(!t.pixels || !draw_scale(t.width,t.height,logical_w(),logical_h(),sx,sy)) return false;
    if(!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.w) || !std::isfinite(r.h)) return false;
    const auto edge=[](float v,int limit) {
        return static_cast<int>(std::clamp(std::ceil(double(v)-.5),0.0,double(limit)));
    };
    x0=edge(r.x*sx,t.width); x1=edge((r.x+r.w)*sx,t.width);
    y0=edge(r.y*sy,t.height); y1=edge((r.y+r.h)*sy,t.height);
    return x0<x1 && y0<y1;
}
void Renderer::plot(std::uint32_t& pixel) const {
    if(!blend_ || color_.a==255) pixel=pack(color_.r,color_.g,color_.b);
    else if(color_.a) pixel=blend(pixel,color_.r,color_.g,color_.b,color_.a);
}
void Renderer::clear() {
    auto& t=target();
    const auto value=pack(color_.r,color_.g,color_.b);
    for(int y=0;y<t.height;++y) std::fill_n(t.pixels+static_cast<std::size_t>(y)*t.stride,t.width,value);
}
void Renderer::fill(const FRect* rect) {
    const FRect whole{0,0,logical_w(),logical_h()};
    int x0=0,y0=0,x1=0,y1=0;
    if(!cover(rect?*rect:whole,x0,y0,x1,y1)) return;
    auto& t=target();
    for(int y=y0;y<y1;++y) {
        auto* row=t.pixels+static_cast<std::size_t>(y)*t.stride;
        if(!blend_ || color_.a==255) std::fill(row+x0,row+x1,pack(color_.r,color_.g,color_.b));
        else for(int x=x0;x<x1;++x) plot(row[x]);
    }
}
void Renderer::outline(const FRect& r) {
    auto& t=target();
    float sx,sy;
    if(!t.pixels || !draw_scale(t.width,t.height,logical_w(),logical_h(),sx,sy)) return;
    if(!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.w) || !std::isfinite(r.h)) return;
    // Keep integral edges in double until clipping so off-screen coordinates cannot overflow int.
    const double x0=std::ceil(double(r.x)*sx-.5),x1=std::ceil((double(r.x)+r.w)*sx-.5);
    const double y0=std::ceil(double(r.y)*sy-.5),y1=std::ceil((double(r.y)+r.h)*sy-.5);
    if(x0>=x1 || y0>=y1) return;
    const long tx=std::max(1L,std::lround(sx)),ty=std::max(1L,std::lround(sy));
    const auto strip=[&](double left,double top,double right,double bottom) {
        const int l=static_cast<int>(std::clamp(left,0.0,double(t.width)));
        const int rgt=static_cast<int>(std::clamp(right,0.0,double(t.width)));
        const int first=static_cast<int>(std::clamp(top,0.0,double(t.height)));
        const int last=static_cast<int>(std::clamp(bottom,0.0,double(t.height)));
        if(l>=rgt) return;
        for(int y=first;y<last;++y) {
            auto* row=t.pixels+static_cast<std::size_t>(y)*t.stride;
            for(int x=l;x<rgt;++x) plot(row[x]);
        }
    };
    if(x1-x0<=2*tx || y1-y0<=2*ty) { strip(x0,y0,x1,y1); return; }
    strip(x0,y0,x1,y0+ty);
    strip(x0,y1-ty,x1,y1);
    strip(x0,y0+ty,x0+tx,y1-ty);
    strip(x1-tx,y0+ty,x1,y1-ty);
}
void Renderer::line(float x1,float y1,float x2,float y2) {
    auto& t=target();
    float sx,sy;
    if(!t.pixels || !draw_scale(t.width,t.height,logical_w(),logical_h(),sx,sy)) return;
    double ax=double(x1)*sx,ay=double(y1)*sy,bx=double(x2)*sx,by=double(y2)*sy;
    if(!std::isfinite(ax) || !std::isfinite(ay) || !std::isfinite(bx) || !std::isfinite(by)) return;
    // Cohen-Sutherland: set the clipped coordinate directly to the pixel-cell boundary.
    const double right=t.width-1,bottom=t.height-1;
    const auto outcode=[&](double x,double y) {
        return (x<-.5?1:x>right+.5?2:0) | (y<-.5?4:y>bottom+.5?8:0);
    };
    const double dx=bx-ax,dy=by-ay,cross=ax*by-ay*bx;
    for(int pass=0;;++pass) {
        const int a=outcode(ax,ay),b=outcode(bx,by);
        if(!(a|b)) break;
        if((a&b) || pass==4) return;
        const int edge=a?a:b;
        double& px=a?ax:bx;
        double& py=a?ay:by;
        if(edge&12) {
            py=edge&4?-.5:bottom+.5;
            px=(dx*py+cross)/dy;
        } else {
            px=edge&1?-.5:right+.5;
            py=(dy*px-cross)/dx;
        }
    }
    int x=std::lround(std::clamp(ax,0.0,right));
    int y=std::lround(std::clamp(ay,0.0,bottom));
    const int end_x=std::lround(std::clamp(bx,0.0,right));
    const int end_y=std::lround(std::clamp(by,0.0,bottom));
    const int step_x=x<end_x?1:-1,step_y=y<end_y?1:-1;
    const std::int64_t span_x=std::abs(end_x-x),span_y=-std::abs(end_y-y);
    std::int64_t error=span_x+span_y;
    for(;;) {
        plot(t.pixels[static_cast<std::size_t>(y)*t.stride+x]);
        if(x==end_x && y==end_y) break;
        const auto twice=2*error;
        if(twice>=span_y) { error+=span_y; x+=step_x; }
        if(twice<=span_x) { error+=span_x; y+=step_y; }
    }
}
std::unique_ptr<Texture> Renderer::texture(const Image& image,ScaleMode mode) {
    if(image.empty()) return nullptr;
    std::unique_ptr<Texture> result(new Texture);
    result->image_=image; result->mode_=mode;
    return result;
}
void Renderer::draw(const Texture& texture,const FRect* source,const FRect* destination) {
    const Image& image=texture.image_;
    const FRect full{0,0,static_cast<float>(image.w),static_cast<float>(image.h)},whole{0,0,logical_w(),logical_h()};
    const FRect& s=source?*source:full; const FRect& d=destination?*destination:whole;
    int x0=0,y0=0,x1=0,y1=0;
    if(image.empty() || d.w<=0 || d.h<=0 || !cover(d,x0,y0,x1,y1)) return;
    auto& t=target();
    float sx,sy;
    if(!t.pixels || !draw_scale(t.width,t.height,whole.w,whole.h,sx,sy)) return;
    const float left=d.x*sx,top=d.y*sy,width=d.w*sx,height=d.h*sy;
    if(!(width>0 && height>0) || !std::isfinite(width) || !std::isfinite(height)) return;
    const bool linear=texture.mode_==ScaleMode::Linear;
    const int mr=texture.mod_.r,mg=texture.mod_.g,mb=texture.mod_.b,ma=texture.mod_.a;
    // Texel positions of each output pixel centre, as GL interpolates the texture coordinates.
    auto sample=[&](float position,int size,int& first,int& second,int& weight) {
        position=std::isfinite(position)?std::clamp(position,0.f,static_cast<float>(size)):0.f;
        if(linear) {
            const float f=position-.5f; const int base=static_cast<int>(std::floor(f));
            weight=static_cast<int>(std::lround((f-base)*256));
            first=std::clamp(base,0,size-1); second=std::clamp(base+1,0,size-1);
        } else { first=second=std::clamp(static_cast<int>(std::floor(position)),0,size-1); weight=0; }
    };
    const auto columns=static_cast<std::size_t>(x1-x0);
    first_.resize(columns); second_.resize(columns); weight_.resize(columns);
    for(std::size_t i=0;i<columns;++i)
        sample(s.x+(x0+static_cast<float>(i)+.5f-left)/width*s.w,image.w,first_[i],second_[i],weight_[i]);
    const auto* texels=image.pixels.data();
    for(int y=y0;y<y1;++y) {
        int r0=0,r1=0,wy=0;
        sample(s.y+(y+.5f-top)/height*s.h,image.h,r0,r1,wy);
        const auto* upper=texels+static_cast<std::size_t>(r0)*image.w*4;
        const auto* lower=texels+static_cast<std::size_t>(r1)*image.w*4;
        auto* row=t.pixels+static_cast<std::size_t>(y)*t.stride;
        for(std::size_t i=0;i<columns;++i) {
            const auto left_byte=static_cast<std::size_t>(first_[i])*4;
            const auto right_byte=static_cast<std::size_t>(second_[i])*4;
            const auto* a=upper+left_byte; const auto* b=upper+right_byte;
            const auto* c=lower+left_byte; const auto* e=lower+right_byte;
            if(!(a[3]|b[3]|c[3]|e[3])) continue;  // fully transparent (most of the font atlas)
            const int wx=weight_[i];
            auto mix=[&](int k) {
                const int above=a[k]*(256-wx)+b[k]*wx,below=c[k]*(256-wx)+e[k]*wx;
                return (above*(256-wy)+below*wy+32768)>>16;
            };
            const int alpha=(mix(3)*ma+127)/255;
            if(!alpha) continue;
            const int r=(mix(0)*mr+127)/255,g=(mix(1)*mg+127)/255,b2=(mix(2)*mb+127)/255;
            auto& pixel=row[static_cast<std::size_t>(x0)+i];
            pixel=alpha==255?pack(r,g,b2):blend(pixel,r,g,b2,alpha);
        }
    }
}
Image Renderer::read_pixels() {
    const auto& t=target();
    Image image;
    if(!t.pixels) return image;
    image.w=t.width; image.h=t.height;
    image.pixels.resize(static_cast<std::size_t>(image.w)*image.h*4);
    auto* out=image.pixels.data();
    for(int y=0;y<t.height;++y) for(int x=0;x<t.width;++x) {
        const auto value=t.pixels[static_cast<std::size_t>(y)*t.stride+x];
        *out++=static_cast<std::uint8_t>(value>>16); *out++=static_cast<std::uint8_t>(value>>8);
        *out++=static_cast<std::uint8_t>(value); *out++=255;
    }
    return image;
}
void Renderer::present() { window_.swap(); target_={}; }
void Renderer::to_window(float x,float y,float& window_x,float& window_y) const {
    int width=0,height=0; output_size(width,height);
    float sx,sy;
    if(!draw_scale(width,height,logical_w(),logical_h(),sx,sy)) { window_x=x; window_y=y; return; }
    window_x=x*sx; window_y=y*sy;
}
void Renderer::from_window(float window_x,float window_y,float& x,float& y) const {
    int width=0,height=0; output_size(width,height);
    x=width>0?window_x*logical_w()/width:window_x; y=height>0?window_y*logical_h()/height:window_y;
}
} // namespace claw
