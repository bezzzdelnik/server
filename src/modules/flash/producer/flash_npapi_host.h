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
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace caspar { namespace flash {

std::wstring url_from_path(const std::wstring& path);
std::string  find_flash_plugin_path();

class flash_npapi_host
{
  public:
    flash_npapi_host(const std::wstring& movie_url, int width, int height);
    ~flash_npapi_host();

    flash_npapi_host(const flash_npapi_host&)            = delete;
    flash_npapi_host& operator=(const flash_npapi_host&) = delete;

    void set_print(const std::function<std::wstring()>& print);

    bool         flash_call(const std::wstring& request, std::wstring& result);
    void         tick();
    bool         draw(std::uint8_t* bgra, int width, int height);
    bool         invalid_rect() const;
    bool         is_empty() const;
    bool         is_ready_to_render() const;
    double       fps() const;
    std::wstring print() const;

  private:
    struct impl;
    impl* impl_;
};

}} // namespace caspar::flash
