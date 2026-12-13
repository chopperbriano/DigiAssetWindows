// DSAsset/ExactJson.h - a small lossless JSON reader (DigiScript Phase 02.1, REV-09).
//
// jsoncpp turns every JSON number into a double (or a 64-bit integer), so a DigiByte Core
// amount such as 90071992.54740993 cannot be compared exactly with the atoms in the
// transaction bytes.  This reader keeps every number as its literal text; strict verification
// converts the literal with checked::parseDecimalAtoms and never touches floating point.
// It is used only on DigiByte Core responses to compare values, never to build anything.
#ifndef DIGIASSET_CORE_DSASSET_EXACTJSON_H
#define DIGIASSET_CORE_DSASSET_EXACTJSON_H

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace DSAsset {

    class ExactJsonError : public std::runtime_error {
    public:
        explicit ExactJsonError(const std::string& m) : std::runtime_error(m) {}
    };

    struct ExactJson {
        enum class Kind { Null, Bool, Number, String, Array, Object };
        Kind kind = Kind::Null;
        std::string text; //number literal exactly as sent, or the (unescaped) string
        bool boolean = false;
        std::vector<ExactJson> items;
        std::vector<std::pair<std::string, ExactJson>> members;

        //member lookup; nullptr if absent or not an object
        const ExactJson* get(const std::string& key) const;
        //array element; nullptr if out of range or not an array
        const ExactJson* at(size_t i) const;
    };

    //throws ExactJsonError on malformed input, duplicate keys, trailing data or nesting deeper than maxDepth
    ExactJson parseExactJson(const std::string& text, size_t maxDepth = 64);

} // namespace DSAsset

#endif
