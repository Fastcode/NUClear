/*
 * MIT License
 *
 * Copyright (c) 2014 NUClear Contributors
 *
 * This file is part of the NUClear codebase.
 * See https://github.com/Fastcode/NUClear for further info.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 * WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef NUCLEAR_UTIL_WRAP_TUPLE_HPP
#define NUCLEAR_UTIL_WRAP_TUPLE_HPP

#include <tuple>
#include <utility>

#include "Sequence.hpp"

namespace NUClear {
namespace util {

    namespace detail {
        template <template <typename> class Wrapper, typename... T, int... Index>
        // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved) the elements in it are moved
        std::tuple<Wrapper<T>...> wrap_tuple(std::tuple<T...>&& data, Sequence<Index...> /*s*/) {
            return std::make_tuple(Wrapper<T>(std::move(std::get<Index>(data)))...);
        }
    }  // namespace detail

    /**
     * Move each element of a tuple into its own wrapper object.
     *
     * @tparam Wrapper The template to wrap each element in
     * @tparam T       The types of the elements in the tuple
     *
     * @param data The tuple with the elements to wrap
     *
     * @return A tuple with each of the elements wrapped
     */
    template <template <typename> class Wrapper, typename... T>
    std::tuple<Wrapper<T>...> wrap_tuple(std::tuple<T...>&& data) {
        return detail::wrap_tuple<Wrapper>(std::move(data), GenerateSequence<0, sizeof...(T)>());
    }

}  // namespace util
}  // namespace NUClear

#endif  // NUCLEAR_UTIL_WRAP_TUPLE_HPP
