#include "net/Html.h"
#include "core/Util.h"
#include <gumbo.h>
#include <cctype>

namespace cg
{
    using Node = HtmlDocument::Node;

    namespace
    {
        void collectText(const GumboNode *n, std::string &out)
        {
            switch (n->type)
            {
                case GUMBO_NODE_TEXT:
                case GUMBO_NODE_WHITESPACE:
                case GUMBO_NODE_CDATA:
                    out += n->v.text.text;
                    out += ' ';
                    break;
                case GUMBO_NODE_ELEMENT:
                case GUMBO_NODE_TEMPLATE:
                {
                    const GumboVector &ch = n->v.element.children;
                    for (unsigned i = 0; i < ch.length; ++i)
                        collectText(static_cast<const GumboNode *>(ch.data[i]), out);
                    break;
                }
                default:
                    break;
            }
        }

        bool walk(const GumboNode *n, const std::function<bool(const Node &)> &pred, std::vector<Node> &out, bool firstOnly)
        {
            if (n->type != GUMBO_NODE_ELEMENT && n->type != GUMBO_NODE_TEMPLATE)
            {
                return false;
            }
            const GumboVector &ch = n->v.element.children;
            for (unsigned i = 0; i < ch.length; ++i)
            {
                auto *c = static_cast<const GumboNode *>(ch.data[i]);
                if (c->type != GUMBO_NODE_ELEMENT && c->type != GUMBO_NODE_TEMPLATE)
                {
                    continue;
                }
                Node node(c);
                if (pred(node))
                {
                    out.push_back(node);
                    if (firstOnly)
                    {
                        return true;
                    }
                }
                if (walk(c, pred, out, firstOnly) && firstOnly)
                {
                    return true;
                }
            }
            return false;
        }
    }

    std::string Node::tag() const
    {
        if (!m_n || (m_n->type != GUMBO_NODE_ELEMENT && m_n->type != GUMBO_NODE_TEMPLATE))
        {
            return {};
        }
        const GumboElement &el = m_n->v.element;
        if (el.tag != GUMBO_TAG_UNKNOWN)
        {
            return gumbo_normalized_tagname(el.tag);
        }
        GumboStringPiece piece = el.original_tag;
        gumbo_tag_from_original_text(&piece);
        return toLower(std::string(piece.data, piece.length));
    }

    std::string Node::attr(const char *name) const
    {
        if (!m_n || m_n->type != GUMBO_NODE_ELEMENT)
        {
            return {};
        }
        const GumboAttribute *a = gumbo_get_attribute(&m_n->v.element.attributes, name);
        return a ? std::string(a->value) : std::string();
    }

    bool Node::hasAttr(const char *name) const
    {
        return m_n && m_n->type == GUMBO_NODE_ELEMENT && gumbo_get_attribute(&m_n->v.element.attributes, name) != nullptr;
    }

    bool Node::hasClass(const std::string &cls) const
    {
        for (const auto &c : split(attr("class"), ' '))
        {
            if (c == cls)
            {
                return true;
            }
        }
        return false;
    }

    std::string Node::text() const
    {
        std::string raw;
        if (m_n)
        {
            collectText(m_n, raw);
        }
        std::string out;
        bool space = false;
        for (char c : raw)
        {
            if (std::isspace(static_cast<unsigned char>(c)))
            {
                space = !out.empty();
            }
            else
            {
                if (space)
                {
                    out += ' ';
                }
                space = false;
                out += c;
            }
        }
        return out;
    }

    std::vector<Node> Node::findAll(const std::function<bool(const Node &)> &pred) const
    {
        std::vector<Node> out;
        if (m_n)
        {
            walk(m_n, pred, out, false);
        }
        return out;
    }

    Node Node::findFirst(const std::function<bool(const Node &)> &pred) const
    {
        std::vector<Node> out;
        if (m_n)
        {
            walk(m_n, pred, out, true);
        }
        return out.empty() ? Node() : out.front();
    }

    HtmlDocument::HtmlDocument(std::string html): m_html(std::move(html))
    {
        m_out = gumbo_parse_with_options(&kGumboDefaultOptions, m_html.data(), m_html.size());
    }

    HtmlDocument::~HtmlDocument()
    {
        if (m_out)
        {
            gumbo_destroy_output(&kGumboDefaultOptions, m_out);
        }
    }

    Node HtmlDocument::root() const
    {
        return m_out ? Node(m_out->root) : Node();
    }

    std::string HtmlDocument::metaContent(const std::string &key) const
    {
        return root().findFirst([&](const Node &n) { return n.tag() == "meta" && (n.attr("name") == key || n.attr("property") == key); }).attr("content");
    }
}
