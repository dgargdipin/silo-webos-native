#include "platform/gles_shell.hpp"

#include <array>
#include <algorithm>
#include <vector>
#include <cstdio>
#include <cstring>

#include <GLES2/gl2.h>

#include "platform/frame_png.hpp"

namespace platform {
namespace {

unsigned buildShader(GLenum type, const char* src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: shader log: %s\n", buf);
    }
    return s;
}

constexpr const char* kVert = R"(
attribute vec2 pos;
attribute vec3 color;
attribute vec4 local;
attribute vec4 shape;
attribute vec2 crop;
varying vec3 tint;
varying vec4 box;
varying vec4 params;
varying vec2 tex;
void main(){
    gl_Position=vec4(pos,0.,1.);
    tint=color;
    box=local;
    params=shape;
    tex=(local.xy-.5)*crop+.5;
})";
constexpr const char* kFrag = R"(
precision mediump float;
uniform sampler2D cover;
varying vec3 tint;
varying vec4 box;
varying vec4 params;
varying vec2 tex;
void main(){
    vec2 p=box.xy;
    vec3 rgb=tint;
    float alpha=1.;
    if (params.y > .5) {
        if (params.z > .5) {
            rgb=texture2D(cover,tex).rgb;
        } else {
            // A quiet landscape for links without artwork. Three ridges
            // and a glow use the same title tint on the card and backdrop.
            vec2 d=(p-vec2(.73,.38))*vec2(1.55,1.);
            float glow=max(0.,1.-1.55*length(d));
            rgb=tint*(.38+.72*glow)+vec3(.39,.28,.18)*glow*glow;
            float y=p.y+.14*p.x;
            rgb*=1.-.28*smoothstep(.57,.575,y+.08*abs(p.x*3.-2.5));
            rgb*=1.-.46*smoothstep(.68,.685,y-.10*abs(p.x*4.-3.));
            rgb*=1.-.56*smoothstep(.84,.85,p.y+.25*p.x);
        }
        if (params.y < 1.5) {
            float light=smoothstep(.20,.75,p.x)*(1.-smoothstep(.48,.99,p.y));
            light*=.30+.70*smoothstep(.04,.33,p.y);
            rgb=mix(vec3(.071,.071,.086),rgb,light);
        } else {
            rgb*=1.-.34*smoothstep(.72,1.,p.y);
        }
    }
    if (params.x > 0.) {
        vec2 q=abs((p-.5)*box.zw)-.5*box.zw+params.x;
        float dist=length(max(q,0.))+min(max(q.x,q.y),0.)-params.x;
        alpha=clamp(.5-dist,0.,1.);
        if (params.w>0.) rgb=mix(rgb,vec3(1.),smoothstep(-params.w-.5,-params.w+.5,dist));
    }
    gl_FragColor=vec4(rgb,alpha);
})";

} // namespace

GlesShellPainter::~GlesShellPainter() {
    for (auto& t : textures_) glDeleteTextures(1, &t.name);
    if (program_) glDeleteProgram(program_);
}

bool GlesShellPainter::init() {
    if (program_) return true;
    program_ = glCreateProgram();
    glAttachShader(program_, buildShader(GL_VERTEX_SHADER, kVert));
    glAttachShader(program_, buildShader(GL_FRAGMENT_SHADER, kFrag));
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "color");
    glBindAttribLocation(program_, 2, "local");
    glBindAttribLocation(program_, 3, "shape");
    glBindAttribLocation(program_, 4, "crop");
    glLinkProgram(program_);
    GLint linked = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        char buf[512];
        glGetProgramInfoLog(program_, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: program log: %s\n", buf);
        glDeleteProgram(program_);
        program_ = 0;
        return false;
    }
    return true;
}

unsigned GlesShellPainter::texture(const std::shared_ptr<const ui::Image>& image, bool& uploaded) {
    if (!image) return 0;
    for (const auto& t : textures_)
        if (t.owner.lock() == image) return t.name;
    if (uploaded || image->width <= 0 || image->height <= 0 ||
        image->rgb.size() != size_t(image->width) * image->height * 3) return 0;
    uploaded = true; // one upload per frame, even after a burst of completions
    unsigned name = 0;
    glGenTextures(1, &name);
    if (!name) return 0;
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, image->width, image->height, 0,
                 GL_RGB, GL_UNSIGNED_BYTE, image->rgb.data());
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &name);
        return 0;
    }
    textures_.push_back({image,name});
    return name;
}

void GlesShellPainter::draw(int width, int height, std::span<const ui::PaintRect> paint) {
    if (width <= 0 || height <= 0 || !init()) return;
    std::erase_if(textures_, [](const Texture& t) {
        if (!t.owner.expired()) return false;
        glDeleteTextures(1, &t.name);
        return true;
    });
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    for (int i=0; i<5; ++i) glEnableVertexAttribArray(i);
    vertices_.reserve(paint.size()*6);
    unsigned current = 0;
    bool uploaded = false;
    auto flush = [&] {
        if (vertices_.empty()) return;
        glBindTexture(GL_TEXTURE_2D,current);
        auto attr = [&](int slot,int count,int offset) {
            glVertexAttribPointer(slot,count,GL_FLOAT,GL_FALSE,sizeof(vertices_[0]),
                                  vertices_.front().data()+offset);
        };
        attr(0,2,0); attr(1,3,2); attr(2,4,5); attr(3,4,9); attr(4,2,13);
        glDrawArrays(GL_TRIANGLES,0,vertices_.size());
        vertices_.clear();
    };
    for (const auto& r : paint) {
        const auto& b = r.rect;
        if (b.w <= 0 || b.h <= 0) continue;
        const unsigned tex = texture(r.image,uploaded);
        if (tex != current) { flush(); current = tex; }
        const float h = float(std::max(b.h,r.fullHeight));
        const float aspect = tex ? b.w * float(r.image->height) / (h*r.image->width) : 1.f;
        const float kind = r.decoration == ui::Decoration::Hero ? 1.f :
                           r.decoration == ui::Decoration::Cover ? 2.f : 0.f;
        auto push = [&](float u,float v) {
            vertices_.push_back({-1.f+2.f*(b.x+u*b.w)/width, 1.f-2.f*(b.y+v*b.h)/height,
                r.color.r/255.f, r.color.g/255.f, r.color.b/255.f, u, v*b.h/h, float(b.w),h,
                float(r.radius), kind, tex ? 1.f : 0.f, float(r.stroke),
                std::min(aspect,1.f),std::min(1.f/aspect,1.f)});
        };
        push(0,0); push(1,0); push(0,1);
        push(1,0); push(1,1); push(0,1);
    }
    flush();
    for (int i=0; i<5; ++i) glDisableVertexAttribArray(i);
}

bool readGlesFramePng(int width, int height, std::string& pngOut) {
    if (width <= 0 || height <= 0) return false;
    glFinish();
    std::vector<uint8_t> bottomUp((size_t)width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    if (glGetError() != GL_NO_ERROR) return false;
    std::vector<uint8_t> topDown(bottomUp.size());
    const size_t stride = (size_t)width * 4;
    for (int y = 0; y < height; ++y)
        std::memcpy(&topDown[(size_t)y * stride], &bottomUp[(size_t)(height - 1 - y) * stride], stride);
    pngOut = encodePng(topDown, width, height);
    return !pngOut.empty();
}

} // namespace platform
