#pragma once
#include "render/canvas.hpp"
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace wr {

// Zero-dependency streaming PDF 1.4 writer using zlib FlateDecode.
// Embeds each device-resolution grayscale Canvas as a crisp 300-DPI DeviceGray page,
// keeping peak RAM to a single Canvas even for 100+ page note exports on Kindle.
class PdfWriter {
public:
    PdfWriter() = default;
    ~PdfWriter();

    bool begin(const std::string& path, int dpi = 300);
    bool add_page(const Canvas& canvas);
    bool finish();
    int page_count() const { return static_cast<int>(page_obj_ids_.size()); }

private:
    std::ofstream ofs_;
    int dpi_ = 300;
    int next_obj_id_ = 3; // 1 = Catalog, 2 = Pages (emitted at finish())
    std::vector<size_t> obj_offsets_; // 1-indexed by obj_id
    std::vector<int> page_obj_ids_;
    bool active_ = false;
};

} // namespace wr
