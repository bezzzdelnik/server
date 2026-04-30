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
#include "frame.h"

#include "geometry.h"
#include "pixel_format.h"

#include <common/array.h>
#include <common/except.h>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

namespace caspar { namespace core {

struct mutable_frame::impl
{
    std::vector<array<std::uint8_t>> image_data_;
    array<std::int32_t>              audio_data_;
    const core::pixel_format_desc    desc_;
    const void*                      tag_;
    frame_geometry                   geometry_ = frame_geometry::get_default();
    mutable_frame::commit_t          commit_;

    impl(const impl&)            = delete;
    impl& operator=(const impl&) = delete;

    impl(const void*                      tag,
         std::vector<array<std::uint8_t>> image_data,
         array<std::int32_t>              audio_data,
         const core::pixel_format_desc&   desc,
         commit_t                         commit)
        : image_data_(std::move(image_data))
        , audio_data_(std::move(audio_data))
        , desc_(desc)
        , tag_(tag)
        , commit_(std::move(commit))
    {
    }
};

mutable_frame::mutable_frame(const void*                      tag,
                             std::vector<array<std::uint8_t>> image_data,
                             array<int32_t>                   audio_data,
                             const core::pixel_format_desc&   desc,
                             commit_t                         commit)
    : impl_(new impl(tag, std::move(image_data), std::move(audio_data), desc, std::move(commit)))
{
}
mutable_frame::mutable_frame(mutable_frame&& other) noexcept
    : impl_(std::move(other.impl_))
{
}
mutable_frame::~mutable_frame() {}
mutable_frame& mutable_frame::operator=(mutable_frame&& other)
{
    impl_ = std::move(other.impl_);
    return *this;
}
void                           mutable_frame::swap(mutable_frame& other) { impl_.swap(other.impl_); }
const core::pixel_format_desc& mutable_frame::pixel_format_desc() const { return impl_->desc_; }
const array<std::uint8_t>& mutable_frame::image_data(std::size_t index) const { return impl_->image_data_.at(index); }
const array<std::int32_t>& mutable_frame::audio_data() const { return impl_->audio_data_; }
array<std::uint8_t>&       mutable_frame::image_data(std::size_t index) { return impl_->image_data_.at(index); }
array<std::int32_t>&       mutable_frame::audio_data() { return impl_->audio_data_; }
std::size_t                mutable_frame::width() const { return impl_->desc_.planes.at(0).width; }
std::size_t                mutable_frame::height() const { return impl_->desc_.planes.at(0).height; }
const void*                mutable_frame::stream_tag() const { return impl_->tag_; }
const frame_geometry&      mutable_frame::geometry() const { return impl_->geometry_; }
frame_geometry&            mutable_frame::geometry() { return impl_->geometry_; }

struct const_frame::impl
{
    mutable std::vector<array<const std::uint8_t>> image_data_;
    array<const std::int32_t>                       audio_data_;
    core::pixel_format_desc                         desc_ = core::pixel_format_desc(pixel_format::invalid);
    const void*                                     tag_;
    frame_geometry                                  geometry_ = frame_geometry::get_default();
    std::any                                        opaque_;
    std::shared_ptr<core::texture>                  texture_;
    mutable const_frame::image_data_provider_t      image_data_provider_;
    mutable std::once_flag                          image_data_once_;
    mutable std::map<frame_buffer_format, array<const std::uint8_t>> image_buffers_;
    mutable std::map<frame_buffer_format, const_frame::image_buffer_provider_t> image_buffer_providers_;
    mutable std::mutex image_buffers_mutex_;

    impl(const void*                            tag,
         std::vector<array<const std::uint8_t>> image_data,
         array<const std::int32_t>              audio_data,
         const core::pixel_format_desc&         desc,
         std::shared_ptr<core::texture>         texture)
        : image_data_(std::move(image_data))
        , audio_data_(std::move(audio_data))
        , desc_(desc)
        , tag_(tag)
        , texture_(texture)
    {
        if (desc_.planes.size() != image_data_.size()) {
            CASPAR_THROW_EXCEPTION(invalid_argument());
        }
    }

    impl(const void*                       tag,
         const_frame::image_data_provider_t image_data_provider,
         array<const std::int32_t>         audio_data,
         const core::pixel_format_desc&    desc,
         std::shared_ptr<core::texture>    texture,
         std::map<frame_buffer_format, const_frame::image_buffer_provider_t> image_buffer_providers)
        : audio_data_(std::move(audio_data))
        , desc_(desc)
        , tag_(tag)
        , texture_(texture)
        , image_data_provider_(std::move(image_data_provider))
        , image_buffer_providers_(std::move(image_buffer_providers))
    {
        if (!image_data_provider_) {
            CASPAR_THROW_EXCEPTION(invalid_argument());
        }
    }

    impl(mutable_frame&& other)
        : image_data_(std::make_move_iterator(other.impl_->image_data_.begin()),
                      std::make_move_iterator(other.impl_->image_data_.end()))
        , audio_data_(std::move(other.impl_->audio_data_))
        , desc_(std::move(other.impl_->desc_))
        , tag_(other.stream_tag())
        , texture_(nullptr)
        , geometry_(std::move(other.impl_->geometry_))
    {
        if (desc_.planes.size() != image_data_.size() && !other.impl_->commit_) {
            CASPAR_THROW_EXCEPTION(invalid_argument());
        }
        if (other.impl_->commit_) {
            opaque_ = other.impl_->commit_(image_data_);
        }
    }

    const array<const std::uint8_t>& image_data(std::size_t index) const
    {
        std::call_once(image_data_once_, [this] {
            if (image_data_provider_) {
                image_data_          = image_data_provider_();
                image_data_provider_ = nullptr;

                if (desc_.planes.size() != image_data_.size()) {
                    CASPAR_THROW_EXCEPTION(invalid_argument());
                }
            }
        });

        return image_data_.at(index);
    }

    const array<const std::uint8_t>& image_data(frame_buffer_format format) const
    {
        {
            std::lock_guard<std::mutex> lock(image_buffers_mutex_);
            auto existing = image_buffers_.find(format);
            if (existing != image_buffers_.end()) {
                return existing->second;
            }
        }

        auto provider = [&] {
            std::lock_guard<std::mutex> lock(image_buffers_mutex_);
            auto existing = image_buffer_providers_.find(format);
            if (existing == image_buffer_providers_.end()) {
                return const_frame::image_buffer_provider_t{};
            }

            return existing->second;
        }();

        if (!provider) {
            if (format == frame_buffer_format::bgra) {
                return image_data(0);
            }

            CASPAR_THROW_EXCEPTION(invalid_argument());
        }

        auto image_buffer = provider();

        std::lock_guard<std::mutex> lock(image_buffers_mutex_);
        auto result = image_buffers_.emplace(format, std::move(image_buffer));
        return result.first->second;
    }

    std::shared_ptr<core::texture> texture() { return texture_; }

    std::size_t width() const { return desc_.planes.at(0).width; }

    std::size_t height() const { return desc_.planes.at(0).height; }

    std::size_t size() const { return desc_.planes.at(0).size; }
};

const_frame::const_frame() {}
const_frame::const_frame(const void*                            tag,
                         std::vector<array<const std::uint8_t>> image_data,
                         array<const std::int32_t>              audio_data,
                         const core::pixel_format_desc&         desc,
                         std::shared_ptr<core::texture>         texture)
    : impl_(new impl(tag, std::move(image_data), std::move(audio_data), desc, texture))
{
}
const_frame::const_frame(const void*                     tag,
                         image_data_provider_t           image_data_provider,
                         array<const std::int32_t>       audio_data,
                         const core::pixel_format_desc&  desc,
                         std::shared_ptr<core::texture>  texture,
                         std::map<frame_buffer_format, image_buffer_provider_t> image_buffer_providers)
    : impl_(new impl(tag,
                     std::move(image_data_provider),
                     std::move(audio_data),
                     desc,
                     texture,
                     std::move(image_buffer_providers)))
{
}
const_frame::const_frame(mutable_frame&& other)
    : impl_(new impl(std::move(other)))
{
}
const_frame::const_frame(const const_frame& other)
    : impl_(other.impl_)
{
}
const_frame::~const_frame() {}
const_frame& const_frame::operator=(const const_frame& other)
{
    impl_ = other.impl_;
    return *this;
}
bool                     const_frame::operator==(const const_frame& other) const { return impl_ == other.impl_; }
bool                     const_frame::operator!=(const const_frame& other) const { return !(*this == other); }
bool                     const_frame::operator<(const const_frame& other) const { return impl_ < other.impl_; }
bool                     const_frame::operator>(const const_frame& other) const { return impl_ > other.impl_; }
const pixel_format_desc& const_frame::pixel_format_desc() const { return impl_->desc_; }
const array<const std::uint8_t>& const_frame::image_data(std::size_t index) const { return impl_->image_data(index); }
const array<const std::uint8_t>& const_frame::image_data(frame_buffer_format format) const
{
    return impl_->image_data(format);
}
const array<const std::int32_t>& const_frame::audio_data() const { return impl_->audio_data_; }
std::shared_ptr<core::texture>   const_frame::texture() const { return impl_->texture(); }
std::size_t                      const_frame::width() const { return impl_->width(); }
std::size_t                      const_frame::height() const { return impl_->height(); }
std::size_t                      const_frame::size() const { return impl_->size(); }
const void*                      const_frame::stream_tag() const { return impl_->tag_; }
const_frame                      const_frame::with_tag(const void* new_tag) const
{
    if (!impl_) {
        return const_frame();
    }

    const_frame new_frame;
    if (impl_->image_data_provider_) {
        new_frame = const_frame(new_tag,
                                impl_->image_data_provider_,
                                impl_->audio_data_,
                                impl_->desc_,
                                impl_->texture_,
                                impl_->image_buffer_providers_);
    } else {
        std::vector<array<const std::uint8_t>> image_data_copy = impl_->image_data_;
        new_frame = const_frame(new_tag, std::move(image_data_copy), impl_->audio_data_, impl_->desc_, impl_->texture_);
    }

    new_frame.impl_->geometry_ = impl_->geometry_;
    if (impl_->opaque_.has_value()) {
        new_frame.impl_->opaque_ = impl_->opaque_;
    }

    return new_frame;
}
const frame_geometry& const_frame::geometry() const { return impl_->geometry_; }
const std::any&       const_frame::opaque() const { return impl_->opaque_; }
const_frame::operator bool() const { return impl_ != nullptr && impl_->desc_.format != core::pixel_format::invalid; }
}} // namespace caspar::core
