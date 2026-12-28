#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace orion {

namespace detail {
inline std::string
percent_decode(std::string_view s)
{
    std::string out;
    for(size_t i = 0; i < s.size(); i++) {
        if(s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            out += static_cast<char>(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}
} // namespace detail

// File name of a PDF address, or "" when the address is not a PDF. Understands plain addresses
// (https://host/dir/a%20b.pdf?x=1) and WebKit's built-in viewer
// (webkit-pdfjs-viewer://pdfjs/web/viewer.html?file=<percent-encoded address>).
inline std::string
pdf_file_name_from_uri(std::string_view uri)
{
    constexpr std::string_view viewer = "webkit-pdfjs-viewer://";
    if(uri.substr(0, viewer.size()) == viewer) {
        size_t q = uri.find_first_of("?#");
        if(q == std::string_view::npos || uri[q] != '?') return "";
        std::string_view query = uri.substr(q + 1);
        query = query.substr(0, query.find('#'));
        while(!query.empty()) {
            size_t amp = query.find('&');
            std::string_view param = query.substr(0, amp);
            query = amp == std::string_view::npos ? std::string_view() : query.substr(amp + 1);
            if(param.substr(0, 5) == "file=") return pdf_file_name_from_uri(detail::percent_decode(param.substr(5)));
        }
        return "";
    }
    size_t end = uri.find_first_of("?#");
    std::string_view path = uri.substr(0, end);
    size_t slash = path.rfind('/');
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    std::string decoded = detail::percent_decode(name);
    if(decoded.size() < 5) return "";
    std::string ext = decoded.substr(decoded.size() - 4);
    for(auto& c : ext) c = static_cast<char>(std::tolower((unsigned char)c));
    if(ext != ".pdf") return "";
    return decoded;
}

// Title to show for a page: the page's own title when it has one, else the PDF file name.
inline std::string
effective_document_title(const char* page_title, const char* uri)
{
    if(page_title && *page_title) return page_title;
    if(!uri) return "";
    return pdf_file_name_from_uri(uri);
}

} // namespace orion
