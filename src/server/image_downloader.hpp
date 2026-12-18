//
//  image_downloader.hpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#ifndef image_downloader_hpp
#define image_downloader_hpp

#include <cstddef>
#include <string>
#include <string_view>

namespace qrcode {
namespace download {
std::size_t image_from_url(std::string_view url, std::string &body);
};
}  // namespace qrcode

#endif /* image_downloader_hpp */
