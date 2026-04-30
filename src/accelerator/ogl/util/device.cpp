/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Robert Nagy, ronag89@gmail.com
 */
#include "device.h"

#include "buffer.h"
#include "context.h"
#include "shader.h"
#include "texture.h"

#include <common/array.h>
#include <common/assert.h>
#include <common/env.h>
#include <common/except.h>
#include <common/gl/gl_check.h>
#include <common/os/thread.h>

#include <GL/glew.h>

#ifdef WIN32
#include "../../d3d/d3d_device.h"
#include <GL/wglew.h>
#endif

#include <boost/asio/deadline_timer.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/property_tree/ptree.hpp>

#include <tbb/concurrent_queue.h>
#include <tbb/concurrent_unordered_map.h>

#include <array>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace caspar { namespace accelerator { namespace ogl {

using namespace boost::asio;

struct device::impl : public std::enable_shared_from_this<impl>
{
    using texture_queue_t = tbb::concurrent_bounded_queue<std::shared_ptr<texture>>;
    using buffer_queue_t  = tbb::concurrent_bounded_queue<std::shared_ptr<buffer>>;

    std::unique_ptr<device_context> context_;

    std::array<std::array<tbb::concurrent_unordered_map<size_t, texture_queue_t>, 4>, 2> device_pools_;
    std::array<tbb::concurrent_unordered_map<size_t, buffer_queue_t>, 2>                 host_pools_;

    GLuint fbo_;
    GLuint uyva_program_ = 0;
    GLuint v210_program_ = 0;

    std::wstring version_;

#ifdef WIN32
    std::shared_ptr<d3d::d3d_device> d3d_device_;
    std::shared_ptr<void>            interop_handle_;
#endif

    io_context                             io_context_;
    decltype(make_work_guard(io_context_)) work_;
    std::thread                            thread_;

    impl()
        : context_(new device_context())
        , work_(make_work_guard(io_context_))
    {
        CASPAR_LOG(info) << L"Initializing OpenGL Device.";

        context_->bind();

        auto err = glewInit();
        if (err != GLEW_OK && err != 4) { // GLEW_ERROR_NO_GLX_DISPLAY
            std::stringstream str;
            str << "Failed to initialize GLEW (" << (int)err << "): " << glewGetErrorString(err) << std::endl;
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info(str.str()));
        }

#ifdef WIN32
        if (wglewInit() != GLEW_OK) {
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to initialize GLEW."));
        }
#endif

        version_ = u16(reinterpret_cast<const char*>(GL2(glGetString(GL_VERSION)))) + L" " +
                   u16(reinterpret_cast<const char*>(GL2(glGetString(GL_VENDOR))));

        CASPAR_LOG(info) << L"Initialized OpenGL " << version();

        if (!GLEW_VERSION_4_5 && !glewIsSupported("GL_ARB_sync GL_ARB_shader_objects GL_ARB_multitexture "
                                                  "GL_ARB_direct_state_access GL_ARB_texture_barrier")) {
            CASPAR_THROW_EXCEPTION(not_supported()
                                   << msg_info("Your graphics card does not meet the minimum hardware requirements "
                                               "since it does not support OpenGL 4.5 or higher."));
        }

        GL(glCreateFramebuffers(1, &fbo_));
        GL(glBindFramebuffer(GL_FRAMEBUFFER, fbo_));

        context_->unbind();

#ifdef WIN32
        if (env::properties().get(L"configuration.html.enable-gpu", false)) {
            d3d_device_ = d3d::d3d_device::get_device();
        }
        if (d3d_device_) {
            interop_handle_ = std::shared_ptr<void>(wglDXOpenDeviceNV(d3d_device_->device()), [](void* p) {
                if (p)
                    wglDXCloseDeviceNV(p);
            });

            if (!interop_handle_)
                CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to initialize d3d interop."));
        }
#endif

        thread_ = std::thread([&] {
            context_->bind();
            set_thread_name(L"OpenGL Device");
            io_context_.run();
            context_->unbind();
        });
    }

    ~impl()
    {
        work_.reset();
        thread_.join();

        context_->bind();

        for (auto& pool : host_pools_)
            pool.clear();

        for (auto& pools : device_pools_)
            for (auto& pool : pools)
                pool.clear();

        if (uyva_program_ != 0) {
            GL(glDeleteProgram(uyva_program_));
        }
        if (v210_program_ != 0) {
            GL(glDeleteProgram(v210_program_));
        }

        GL(glDeleteFramebuffers(1, &fbo_));
    }

    template <typename Func>
    auto spawn_async(Func&& func)
    {
        using result_type = decltype(func(std::declval<yield_context>()));
        using task_type   = std::packaged_task<result_type(yield_context)>;

        auto task   = task_type(std::forward<Func>(func));
        auto future = task.get_future();
        boost::asio::spawn(io_context_, std::move(task), [](std::exception_ptr e) {
            if (e)
                std::rethrow_exception(e);
        });
        return future;
    }

    template <typename Func>
    auto dispatch_async(Func&& func)
    {
        using result_type = decltype(func());
        using task_type   = std::packaged_task<result_type()>;

        auto task   = task_type(std::forward<Func>(func));
        auto future = task.get_future();
        boost::asio::dispatch(io_context_, std::move(task));
        return future;
    }

    template <typename Func>
    auto dispatch_sync(Func&& func) -> decltype(func())
    {
        return dispatch_async(std::forward<Func>(func)).get();
    }

    std::wstring version() { return version_; }

    std::shared_ptr<texture> create_texture(int width, int height, int stride, common::bit_depth depth, bool clear)
    {
        CASPAR_VERIFY(stride > 0 && stride < 5);
        CASPAR_VERIFY(width > 0 && height > 0);

        auto depth_pool_index = depth == common::bit_depth::bit8 ? 0 : 1;

        // TODO (perf) Shared pool.
        auto pool = &device_pools_[depth_pool_index][stride - 1][(width << 16 & 0xFFFF0000) | (height & 0x0000FFFF)];

        std::shared_ptr<texture> tex;
        if (!pool->try_pop(tex)) {
            tex = std::make_shared<texture>(width, height, stride, depth);
        }
        tex->set_depth(depth);

        if (clear) {
            tex->clear();
        }

        auto ptr = tex.get();
        return std::shared_ptr<texture>(
            ptr, [tex = std::move(tex), pool, self = shared_from_this()](texture*) mutable { pool->push(tex); });
    }

    std::shared_ptr<buffer> create_buffer(int size, bool write)
    {
        CASPAR_VERIFY(size > 0);

        // TODO (perf) Shared pool.
        auto pool = &host_pools_[static_cast<int>(write ? 1 : 0)][size];

        std::shared_ptr<buffer> buf;
        if (!pool->try_pop(buf)) {
            // TODO (perf) Avoid blocking in create_array.
            dispatch_sync([&] { buf = std::make_shared<buffer>(size, write); });
        }

        auto ptr = buf.get();
        return std::shared_ptr<buffer>(ptr, [buf = std::move(buf), self = shared_from_this()](buffer*) mutable {
            auto pool = &self->host_pools_[static_cast<int>(buf->write() ? 1 : 0)][buf->size()];
            pool->push(std::move(buf));
        });
    }

    array<uint8_t> create_array(int size)
    {
        auto buf = create_buffer(size, true);
        auto ptr = reinterpret_cast<uint8_t*>(buf->data());
        return array<uint8_t>(ptr, buf->size(), std::move(buf));
    }

    GLuint get_uyva_program()
    {
        if (uyva_program_ != 0) {
            return uyva_program_;
        }

        static const char* source = R"(
#version 450
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D source_tex;
layout(std430, binding = 0) buffer Output
{
    uint data[];
};

uniform int width;
uniform int height;

vec3 rgb_to_yuv(vec3 rgb)
{
    float y = 16.0 + 219.0 * dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    float u = 128.0 + 224.0 * dot(rgb, vec3(-0.114572, -0.385428, 0.5));
    float v = 128.0 + 224.0 * dot(rgb, vec3(0.5, -0.454153, -0.045847));
    return clamp(vec3(y, u, v), 0.0, 255.0);
}

uint pack4(uint a, uint b, uint c, uint d)
{
    return (a & 255u) | ((b & 255u) << 8) | ((c & 255u) << 16) | ((d & 255u) << 24);
}

void main()
{
    uint group_x = gl_GlobalInvocationID.x;
    uint y = gl_GlobalInvocationID.y;
    uint base_x = group_x * 4u;

    if (base_x >= uint(width) || y >= uint(height)) {
        return;
    }

    vec4 c0 = texelFetch(source_tex, ivec2(int(base_x + 0u), int(y)), 0);
    vec4 c1 = texelFetch(source_tex, ivec2(int(base_x + 1u), int(y)), 0);
    vec4 c2 = texelFetch(source_tex, ivec2(int(base_x + 2u), int(y)), 0);
    vec4 c3 = texelFetch(source_tex, ivec2(int(base_x + 3u), int(y)), 0);

    vec3 yuv0 = rgb_to_yuv(c0.rgb);
    vec3 yuv1 = rgb_to_yuv(c1.rgb);
    vec3 yuv2 = rgb_to_yuv(c2.rgb);
    vec3 yuv3 = rgb_to_yuv(c3.rgb);

    uint y0 = uint(round(yuv0.x));
    uint y1 = uint(round(yuv1.x));
    uint y2 = uint(round(yuv2.x));
    uint y3 = uint(round(yuv3.x));
    uint u0 = uint(round((yuv0.y + yuv1.y) * 0.5));
    uint v0 = uint(round((yuv0.z + yuv1.z) * 0.5));
    uint u1 = uint(round((yuv2.y + yuv3.y) * 0.5));
    uint v1 = uint(round((yuv2.z + yuv3.z) * 0.5));

    uint groups_per_row = uint(width) / 4u;
    uint yuv_index = y * groups_per_row * 2u + group_x * 2u;
    data[yuv_index + 0u] = pack4(u0, y0, v0, y1);
    data[yuv_index + 1u] = pack4(u1, y2, v1, y3);

    uint alpha_index = uint(width) * uint(height) / 2u + y * groups_per_row + group_x;
    data[alpha_index] = pack4(uint(round(c0.a * 255.0)),
                              uint(round(c1.a * 255.0)),
                              uint(round(c2.a * 255.0)),
                              uint(round(c3.a * 255.0)));
}
)";

        GLuint shader = GL2(glCreateShader(GL_COMPUTE_SHADER));
        GL(glShaderSource(shader, 1, &source, nullptr));
        GL(glCompileShader(shader));

        GLint status = GL_FALSE;
        GL(glGetShaderiv(shader, GL_COMPILE_STATUS, &status));
        if (status != GL_TRUE) {
            GLint log_length = 0;
            GL(glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length));
            std::string log(log_length, '\0');
            if (log_length > 0) {
                GL(glGetShaderInfoLog(shader, log_length, nullptr, log.data()));
            }
            GL(glDeleteShader(shader));
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to compile UYVA compute shader: " + log));
        }

        uyva_program_ = GL2(glCreateProgram());
        GL(glAttachShader(uyva_program_, shader));
        GL(glLinkProgram(uyva_program_));
        GL(glDeleteShader(shader));

        GL(glGetProgramiv(uyva_program_, GL_LINK_STATUS, &status));
        if (status != GL_TRUE) {
            GLint log_length = 0;
            GL(glGetProgramiv(uyva_program_, GL_INFO_LOG_LENGTH, &log_length));
            std::string log(log_length, '\0');
            if (log_length > 0) {
                GL(glGetProgramInfoLog(uyva_program_, log_length, nullptr, log.data()));
            }
            GL(glDeleteProgram(uyva_program_));
            uyva_program_ = 0;
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to link UYVA compute shader: " + log));
        }

        return uyva_program_;
    }

    GLuint get_v210_program()
    {
        if (v210_program_ != 0) {
            return v210_program_;
        }

        static const char* source = R"(
#version 450
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D source_tex;
layout(std430, binding = 0) buffer Output
{
    uint data[];
};

uniform int width;
uniform int height;
uniform int row_words;
uniform int color_space;

vec3 rgb_to_yuv10(vec3 rgb)
{
    vec3 yuv;
    if (color_space == 1) {
        yuv.x = 64.0 + 876.0 * dot(rgb, vec3(0.2627, 0.6780, 0.0593));
        yuv.y = 512.0 + 896.0 * dot(rgb, vec3(-0.13963, -0.36037, 0.5));
        yuv.z = 512.0 + 896.0 * dot(rgb, vec3(0.5, -0.459786, -0.040214));
    } else {
        yuv.x = 64.0 + 876.0 * dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        yuv.y = 512.0 + 896.0 * dot(rgb, vec3(-0.114572, -0.385428, 0.5));
        yuv.z = 512.0 + 896.0 * dot(rgb, vec3(0.5, -0.454153, -0.045847));
    }
    return clamp(yuv, 0.0, 1023.0);
}

vec4 fetch_or_black(uint x, uint y)
{
    if (x >= uint(width)) {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    return texelFetch(source_tex, ivec2(int(x), int(y)), 0);
}

uint pack3(uint a, uint b, uint c)
{
    return (a & 1023u) | ((b & 1023u) << 10) | ((c & 1023u) << 20);
}

void main()
{
    uint group_x = gl_GlobalInvocationID.x;
    uint y = gl_GlobalInvocationID.y;
    uint base_x = group_x * 6u;

    if (base_x >= uint(width) || y >= uint(height)) {
        return;
    }

    vec3 p0 = rgb_to_yuv10(fetch_or_black(base_x + 0u, y).rgb);
    vec3 p1 = rgb_to_yuv10(fetch_or_black(base_x + 1u, y).rgb);
    vec3 p2 = rgb_to_yuv10(fetch_or_black(base_x + 2u, y).rgb);
    vec3 p3 = rgb_to_yuv10(fetch_or_black(base_x + 3u, y).rgb);
    vec3 p4 = rgb_to_yuv10(fetch_or_black(base_x + 4u, y).rgb);
    vec3 p5 = rgb_to_yuv10(fetch_or_black(base_x + 5u, y).rgb);

    uint y0 = uint(round(p0.x));
    uint y1 = uint(round(p1.x));
    uint y2 = uint(round(p2.x));
    uint y3 = uint(round(p3.x));
    uint y4 = uint(round(p4.x));
    uint y5 = uint(round(p5.x));
    uint u0 = uint(round((p0.y + p1.y) * 0.5));
    uint v0 = uint(round((p0.z + p1.z) * 0.5));
    uint u2 = uint(round((p2.y + p3.y) * 0.5));
    uint v2 = uint(round((p2.z + p3.z) * 0.5));
    uint u4 = uint(round((p4.y + p5.y) * 0.5));
    uint v4 = uint(round((p4.z + p5.z) * 0.5));

    uint index = y * uint(row_words) + group_x * 4u;
    data[index + 0u] = pack3(u0, y0, v0);
    data[index + 1u] = pack3(y1, u2, y2);
    data[index + 2u] = pack3(v2, y3, u4);
    data[index + 3u] = pack3(y4, v4, y5);
}
)";

        GLuint shader = GL2(glCreateShader(GL_COMPUTE_SHADER));
        GL(glShaderSource(shader, 1, &source, nullptr));
        GL(glCompileShader(shader));

        GLint status = GL_FALSE;
        GL(glGetShaderiv(shader, GL_COMPILE_STATUS, &status));
        if (status != GL_TRUE) {
            GLint log_length = 0;
            GL(glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length));
            std::string log(log_length, '\0');
            if (log_length > 0) {
                GL(glGetShaderInfoLog(shader, log_length, nullptr, log.data()));
            }
            GL(glDeleteShader(shader));
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to compile v210 compute shader: " + log));
        }

        v210_program_ = GL2(glCreateProgram());
        GL(glAttachShader(v210_program_, shader));
        GL(glLinkProgram(v210_program_));
        GL(glDeleteShader(shader));

        GL(glGetProgramiv(v210_program_, GL_LINK_STATUS, &status));
        if (status != GL_TRUE) {
            GLint log_length = 0;
            GL(glGetProgramiv(v210_program_, GL_INFO_LOG_LENGTH, &log_length));
            std::string log(log_length, '\0');
            if (log_length > 0) {
                GL(glGetProgramInfoLog(v210_program_, log_length, nullptr, log.data()));
            }
            GL(glDeleteProgram(v210_program_));
            v210_program_ = 0;
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to link v210 compute shader: " + log));
        }

        return v210_program_;
    }

    std::future<std::shared_ptr<texture>>
    copy_async(const array<const uint8_t>& source, int width, int height, int stride, common::bit_depth depth)
    {
        return dispatch_async([=, this] {
            std::shared_ptr<buffer> buf;

            auto tmp = source.storage<std::shared_ptr<buffer>>();
            if (tmp) {
                buf = *tmp;
            } else {
                buf = create_buffer(static_cast<int>(source.size()), true);
                // TODO (perf) Copy inside a TBB worker.
                std::memcpy(buf->data(), source.data(), source.size());
            }

            auto tex = create_texture(width, height, stride, depth, false);
            tex->copy_from(*buf);
            // TODO (perf) save tex on source
            return tex;
        });
    }

    std::future<array<const uint8_t>> copy_async(const std::shared_ptr<texture>& source)
    {
        return spawn_async([=, this](yield_context yield) {
            auto buf = create_buffer(source->size(), false);
            source->copy_to(*buf);

            auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

            GL(glFlush());

            deadline_timer timer(io_context_);
            for (auto n = 0; true; ++n) {
                // TODO (perf) Smarter non-polling solution?
                timer.expires_from_now(boost::posix_time::milliseconds(2));
                timer.async_wait(yield);

                auto wait = glClientWaitSync(fence, 0, 1);
                if (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED) {
                    break;
                }
            }

            glDeleteSync(fence);

            auto ptr  = reinterpret_cast<uint8_t*>(buf->data());
            auto size = buf->size();
            return array<const uint8_t>(ptr, size, std::move(buf));
        });
    }

    std::future<array<const uint8_t>> copy_uyva_async(const std::shared_ptr<texture>& source)
    {
        return spawn_async([=, this](yield_context yield) {
            if (source->depth() != common::bit_depth::bit8 || source->stride() != 4 || source->width() % 4 != 0) {
                CASPAR_THROW_EXCEPTION(invalid_argument());
            }

            const auto size = source->width() * source->height() * 3;
            auto       buf  = create_buffer(size, false);

            auto program = get_uyva_program();
            GL(glUseProgram(program));
            GL(glBindTextureUnit(0, source->id()));
            GL(glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf->id()));
            GL(glUniform1i(glGetUniformLocation(program, "source_tex"), 0));
            GL(glUniform1i(glGetUniformLocation(program, "width"), source->width()));
            GL(glUniform1i(glGetUniformLocation(program, "height"), source->height()));

            const auto groups_x = static_cast<GLuint>((source->width() / 4 + 15) / 16);
            const auto groups_y = static_cast<GLuint>((source->height() + 15) / 16);
            GL(glDispatchCompute(groups_x, groups_y, 1));
            GL(glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT));

            auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            GL(glFlush());

            deadline_timer timer(io_context_);
            for (auto n = 0; true; ++n) {
                timer.expires_from_now(boost::posix_time::milliseconds(2));
                timer.async_wait(yield);

                auto wait = glClientWaitSync(fence, 0, 1);
                if (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED) {
                    break;
                }
            }

            glDeleteSync(fence);
            GL(glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0));
            GL(glUseProgram(0));

            auto ptr = reinterpret_cast<uint8_t*>(buf->data());
            return array<const uint8_t>(ptr, buf->size(), std::move(buf));
        });
    }

    std::future<array<const uint8_t>> copy_v210_async(const std::shared_ptr<texture>& source, core::color_space color_space)
    {
        return spawn_async([=, this](yield_context yield) {
            if ((source->depth() != common::bit_depth::bit8 && source->depth() != common::bit_depth::bit16) ||
                source->stride() != 4) {
                CASPAR_THROW_EXCEPTION(invalid_argument());
            }

            const auto row_bytes = ((source->width() + 47) / 48) * 128;
            const auto row_words = row_bytes / 4;
            const auto size      = row_bytes * source->height();
            auto       buf       = create_buffer(size, false);

            auto program = get_v210_program();
            GL(glUseProgram(program));
            GL(glBindTextureUnit(0, source->id()));
            GL(glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf->id()));
            GL(glUniform1i(glGetUniformLocation(program, "source_tex"), 0));
            GL(glUniform1i(glGetUniformLocation(program, "width"), source->width()));
            GL(glUniform1i(glGetUniformLocation(program, "height"), source->height()));
            GL(glUniform1i(glGetUniformLocation(program, "row_words"), row_words));
            GL(glUniform1i(glGetUniformLocation(program, "color_space"), color_space == core::color_space::bt2020 ? 1 : 0));

            const auto groups_per_row = static_cast<GLuint>((source->width() + 5) / 6);
            const auto groups_x       = static_cast<GLuint>((groups_per_row + 15) / 16);
            const auto groups_y       = static_cast<GLuint>((source->height() + 15) / 16);
            GL(glDispatchCompute(groups_x, groups_y, 1));
            GL(glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT));

            auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            GL(glFlush());

            deadline_timer timer(io_context_);
            for (auto n = 0; true; ++n) {
                timer.expires_from_now(boost::posix_time::milliseconds(2));
                timer.async_wait(yield);

                auto wait = glClientWaitSync(fence, 0, 1);
                if (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED) {
                    break;
                }
            }

            glDeleteSync(fence);
            GL(glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0));
            GL(glUseProgram(0));

            auto ptr = reinterpret_cast<uint8_t*>(buf->data());
            return array<const uint8_t>(ptr, buf->size(), std::move(buf));
        });
    }

#ifdef WIN32
    std::future<std::shared_ptr<texture>>
    copy_async(GLuint source, int width, int height, int stride, common::bit_depth depth)
    {
        return spawn_async([=, this](yield_context yield) {
            auto tex = create_texture(width, height, stride, depth, false);

            tex->copy_from(source);

            auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

            GL(glFlush());

            deadline_timer timer(io_context_);
            for (auto n = 0; true; ++n) {
                // TODO (perf) Smarter non-polling solution?
                timer.expires_from_now(boost::posix_time::milliseconds(2));
                timer.async_wait(yield);

                auto wait = glClientWaitSync(fence, 0, 1);
                if (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED) {
                    break;
                }
            }

            glDeleteSync(fence);

            return tex;
        });
    }
#endif

    boost::property_tree::wptree info() const
    {
        boost::property_tree::wptree info;

        boost::property_tree::wptree pooled_device_buffers;
        size_t                       total_pooled_device_buffer_size  = 0;
        size_t                       total_pooled_device_buffer_count = 0;

        for (size_t i = 0; i < device_pools_.size(); ++i) {
            auto& depth_pools = device_pools_.at(i);
            for (size_t j = 0; j < depth_pools.size(); ++j) {
                auto& pools      = depth_pools.at(j);
                bool  mipmapping = j > 3;
                auto  stride     = mipmapping ? j - 3 : j + 1;

                for (auto& pool : pools) {
                    auto width  = pool.first >> 16;
                    auto height = pool.first & 0x0000FFFF;
                    auto size   = width * height * stride;
                    auto count  = pool.second.size();

                    if (count == 0)
                        continue;

                    boost::property_tree::wptree pool_info;

                    pool_info.add(L"stride", stride);
                    pool_info.add(L"mipmapping", mipmapping);
                    pool_info.add(L"width", width);
                    pool_info.add(L"height", height);
                    pool_info.add(L"size", size);
                    pool_info.add(L"count", count);

                    total_pooled_device_buffer_size += size * count;
                    total_pooled_device_buffer_count += count;

                    pooled_device_buffers.add_child(L"device_buffer_pool", pool_info);
                }
            }
        }

        info.add_child(L"gl.details.pooled_device_buffers", pooled_device_buffers);

        boost::property_tree::wptree pooled_host_buffers;
        size_t                       total_read_size   = 0;
        size_t                       total_write_size  = 0;
        size_t                       total_read_count  = 0;
        size_t                       total_write_count = 0;

        for (size_t i = 0; i < host_pools_.size(); ++i) {
            auto& pools    = host_pools_.at(i);
            auto  is_write = i == 1;

            for (auto& pool : pools) {
                auto size  = pool.first;
                auto count = pool.second.size();

                if (count == 0)
                    continue;

                boost::property_tree::wptree pool_info;

                pool_info.add(L"usage", is_write ? L"write_only" : L"read_only");
                pool_info.add(L"size", size);
                pool_info.add(L"count", count);

                pooled_host_buffers.add_child(L"host_buffer_pool", pool_info);

                (is_write ? total_write_count : total_read_count) += count;
                (is_write ? total_write_size : total_read_size) += size * count;
            }
        }

        info.add_child(L"gl.details.pooled_host_buffers", pooled_host_buffers);
        info.add(L"gl.summary.pooled_device_buffers.total_count", total_pooled_device_buffer_count);
        info.add(L"gl.summary.pooled_device_buffers.total_size", total_pooled_device_buffer_size);
        // info.add_child(L"gl.summary.all_device_buffers", texture::info());
        info.add(L"gl.summary.pooled_host_buffers.total_read_count", total_read_count);
        info.add(L"gl.summary.pooled_host_buffers.total_write_count", total_write_count);
        info.add(L"gl.summary.pooled_host_buffers.total_read_size", total_read_size);
        info.add(L"gl.summary.pooled_host_buffers.total_write_size", total_write_size);
        info.add_child(L"gl.summary.all_host_buffers", buffer::info());

        return info;
    }

    std::future<void> gc()
    {
        return spawn_async([this](yield_context yield) {
            CASPAR_LOG(info) << " ogl: Running GC.";

            try {
                for (auto& depth_pools : device_pools_) {
                    for (auto& pools : depth_pools) {
                        for (auto& pool : pools)
                            pool.second.clear();
                    }
                }
                for (auto& pools : host_pools_) {
                    for (auto& pool : pools)
                        pool.second.clear();
                }
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
            }
        });
    }
};

device::device()
    : impl_(new impl())
{
}
device::~device() {}
std::shared_ptr<texture> device::create_texture(int width, int height, int stride, common::bit_depth depth)
{
    return impl_->create_texture(width, height, stride, depth, true);
}
array<uint8_t> device::create_array(int size) { return impl_->create_array(size); }
std::future<std::shared_ptr<texture>>
device::copy_async(const array<const uint8_t>& source, int width, int height, int stride, common::bit_depth depth)
{
    return impl_->copy_async(source, width, height, stride, depth);
}
std::future<array<const uint8_t>> device::copy_async(const std::shared_ptr<texture>& source)
{
    return impl_->copy_async(source);
}
std::future<array<const uint8_t>> device::copy_uyva_async(const std::shared_ptr<texture>& source)
{
    return impl_->copy_uyva_async(source);
}
std::future<array<const uint8_t>> device::copy_v210_async(const std::shared_ptr<texture>& source,
                                                          core::color_space                color_space)
{
    return impl_->copy_v210_async(source, color_space);
}

#ifdef WIN32
std::shared_ptr<void> device::d3d_interop() const { return impl_->interop_handle_; }
std::future<std::shared_ptr<texture>>
device::copy_async(GLuint source, int width, int height, int stride, common::bit_depth depth)
{
    return impl_->copy_async(source, width, height, stride, depth);
}
#endif

void device::dispatch(std::function<void()> func) { boost::asio::dispatch(impl_->io_context_, std::move(func)); }
std::wstring                 device::version() const { return impl_->version(); }
boost::property_tree::wptree device::info() const { return impl_->info(); }
std::future<void>            device::gc() { return impl_->gc(); }
}}} // namespace caspar::accelerator::ogl
