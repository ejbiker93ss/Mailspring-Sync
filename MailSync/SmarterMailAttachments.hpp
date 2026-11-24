#pragma once
#include <regex>
#include <string>

namespace SmarterMailAttachments {
// Forwarded / pasted images sometimes arrive with neither a file extension nor
// a useful MIME type. Only recognize image formats with known binary signatures.
inline std::string imageType(const std::string & bytes) {
    if (bytes.size() >= 8 && bytes.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0) return "image/png";
    if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xff &&
        (unsigned char)bytes[1] == 0xd8 && (unsigned char)bytes[2] == 0xff) return "image/jpeg";
    if (bytes.size() >= 6 && (bytes.compare(0, 6, "GIF87a") == 0 || bytes.compare(0, 6, "GIF89a") == 0)) return "image/gif";
    if (bytes.size() >= 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) return "image/webp";
    return "";
}

inline std::string contentType(const std::string & declared, const std::string & bytes) {
    if (!declared.empty() && declared != "application/octet-stream") return declared;
    const auto detected = imageType(bytes);
    return detected.empty() ? (declared.empty() ? "application/octet-stream" : declared) : detected;
}

inline std::string uploadName(const std::string & filename, const std::string & type) {
    // Preserve named attachments and all unknown file types. SmarterMail rejects
    // extensionless files, so supply the extension for a positively identified image.
    if (filename.find_last_of('.') != std::string::npos) return filename;
    if (type == "image/png") return filename + ".png";
    if (type == "image/jpeg") return filename + ".jpg";
    if (type == "image/gif") return filename + ".gif";
    if (type == "image/webp") return filename + ".webp";
    return filename;
}

inline bool embeddedDataImage(const std::string & html, const std::string & dataUrl) {
    // Match an actual image source, not a data URL mentioned in the email text.
    // Compare the full URL, including its closing quote, to require identical bytes.
    static const std::regex imageTag(R"(<img\b)", std::regex::icase);
    static const std::regex source(R"(\ssrc\s*=\s*(["']))", std::regex::icase);
    for (std::sregex_iterator it(html.begin(), html.end(), imageTag), end; it != end; ++it) {
        const auto tagStart = (size_t)it->position() + it->length();
        const auto tagEnd = html.find('>', tagStart);
        if (tagEnd == std::string::npos) continue;
        std::match_results<std::string::const_iterator> match;
        if (!std::regex_search(html.begin() + tagStart, html.begin() + tagEnd, match, source)) continue;
        const auto start = tagStart + (size_t)match.position() + match.length();
        if (html.compare(start, dataUrl.size(), dataUrl) == 0 &&
            start + dataUrl.size() < tagEnd && html[start + dataUrl.size()] == match.str(1)[0]) return true;
    }
    return false;
}
}
