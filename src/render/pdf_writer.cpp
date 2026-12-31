#include "render/pdf_writer.hpp"
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <zlib.h>

namespace wr {

PdfWriter::~PdfWriter() {
    if (active_) {
        ofs_.close();
        active_ = false;
    }
}

bool PdfWriter::begin(const std::string& path, int dpi) {
    if (active_) ofs_.close();
    dpi_ = (dpi > 0) ? dpi : 300;
    next_obj_id_ = 3;
    obj_offsets_.assign(3, 0);
    page_obj_ids_.clear();

    ofs_.open(path, std::ios::binary | std::ios::trunc);
    if (!ofs_.is_open()) return false;

    // PDF 1.4 header + standard binary comment
    const char header[] = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    ofs_.write(header, sizeof(header) - 1);
    active_ = ofs_.good();
    return active_;
}

bool PdfWriter::add_page(const Canvas& canvas) {
    if (!active_) return false;
    const int W = canvas.width();
    const int H = canvas.height();
    if (W <= 0 || H <= 0) return false;

    const uLong raw_len = static_cast<uLong>(W) * static_cast<uLong>(H);
    uLong comp_bound = compressBound(raw_len);
    std::vector<uint8_t> comp(comp_bound);
    uLong comp_len = comp_bound;
    if (compress2(comp.data(), &comp_len, canvas.data(), raw_len, Z_DEFAULT_COMPRESSION) != Z_OK) {
        return false;
    }

    const int img_obj = next_obj_id_++;
    const int content_obj = next_obj_id_++;
    const int page_obj = next_obj_id_++;
    if (static_cast<int>(obj_offsets_.size()) < next_obj_id_) {
        obj_offsets_.resize(static_cast<size_t>(next_obj_id_), 0);
    }

    char wpt[32], hpt[32];
    std::snprintf(wpt, sizeof(wpt), "%.2f", W * 72.0 / dpi_);
    std::snprintf(hpt, sizeof(hpt), "%.2f", H * 72.0 / dpi_);

    // 1. Grayscale Image XObject (FlateDecode)
    obj_offsets_[static_cast<size_t>(img_obj)] = static_cast<size_t>(ofs_.tellp());
    ofs_ << img_obj << " 0 obj\n"
         << "<< /Type /XObject /Subtype /Image"
         << " /Width " << W << " /Height " << H
         << " /ColorSpace /DeviceGray /BitsPerComponent 8"
         << " /Filter /FlateDecode /Length " << comp_len << " >>\n"
         << "stream\n";
    ofs_.write(reinterpret_cast<const char*>(comp.data()), static_cast<std::streamsize>(comp_len));
    ofs_ << "\nendstream\nendobj\n";

    // 2. Content stream placing the image full-bleed across the exact device MediaBox
    std::string stream_cmd = std::string("q ") + wpt + " 0 0 " + hpt + " 0 0 cm /Im0 Do Q\n";
    obj_offsets_[static_cast<size_t>(content_obj)] = static_cast<size_t>(ofs_.tellp());
    ofs_ << content_obj << " 0 obj\n"
         << "<< /Length " << stream_cmd.size() << " >>\n"
         << "stream\n"
         << stream_cmd
         << "endstream\nendobj\n";

    // 3. Page dictionary
    obj_offsets_[static_cast<size_t>(page_obj)] = static_cast<size_t>(ofs_.tellp());
    ofs_ << page_obj << " 0 obj\n"
         << "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " << wpt << " " << hpt << "]"
         << " /Resources << /XObject << /Im0 " << img_obj << " 0 R >> >>"
         << " /Contents " << content_obj << " 0 R >>\n"
         << "endobj\n";

    page_obj_ids_.push_back(page_obj);
    return ofs_.good();
}

bool PdfWriter::finish() {
    if (!active_) return false;
    active_ = false;
    if (page_obj_ids_.empty()) {
        ofs_.close();
        return false;
    }

    // Object 1: Catalog
    obj_offsets_[1] = static_cast<size_t>(ofs_.tellp());
    ofs_ << "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    // Object 2: Pages
    obj_offsets_[2] = static_cast<size_t>(ofs_.tellp());
    ofs_ << "2 0 obj\n<< /Type /Pages /Kids [";
    for (size_t i = 0; i < page_obj_ids_.size(); ++i) {
        if (i > 0) ofs_ << " ";
        ofs_ << page_obj_ids_[i] << " 0 R";
    }
    ofs_ << "] /Count " << page_obj_ids_.size() << " >>\nendobj\n";

    // Cross-reference table
    size_t xref_offset = static_cast<size_t>(ofs_.tellp());
    int total_objs = next_obj_id_;
    ofs_ << "xref\n0 " << total_objs << "\n";
    ofs_ << "0000000000 65535 f \n";
    char line[32];
    for (int id = 1; id < total_objs; ++id) {
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", obj_offsets_[static_cast<size_t>(id)]);
        ofs_ << line;
    }

    // Trailer
    ofs_ << "trailer\n<< /Size " << total_objs << " /Root 1 0 R >>\n"
         << "startxref\n" << xref_offset << "\n%%EOF\n";

    bool ok = ofs_.good();
    ofs_.close();
    return ok;
}

} // namespace wr
