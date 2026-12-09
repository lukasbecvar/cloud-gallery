#pragma once

#include <functional>
#include <string>
#include <vector>

struct GumboInternalNode;
struct GumboInternalOutput;

namespace cg
{
    class HtmlDocument
    {
        public:
            class Node
            {
                public:
                    Node() = default;
                    explicit Node(const GumboInternalNode *n): m_n(n) {}
                    bool isNull() const { return m_n == nullptr; }
                    std::string tag() const; // lower-case, "" for non-elements
                    std::string attr(const char *name) const; // "" if absent
                    bool hasAttr(const char *name) const;
                    bool hasClass(const std::string &cls) const;
                    std::string text() const; // whitespace-collapsed text content
                    std::vector<Node> findAll(const std::function<bool(const Node &)> &pred) const;
                    Node findFirst(const std::function<bool(const Node &)> &pred) const;

                private:
                    const GumboInternalNode *m_n = nullptr;
            };

            explicit HtmlDocument(std::string html);
            ~HtmlDocument();
            HtmlDocument(const HtmlDocument &) = delete;
            HtmlDocument &operator=(const HtmlDocument &) = delete;
            Node root() const;
            std::string metaContent(const std::string &nameOrProperty) const;

        private:
            std::string m_html; // gumbo points into this buffer
            GumboInternalOutput *m_out = nullptr;
    };
}
