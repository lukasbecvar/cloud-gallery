// host parsers against recorded responses (tests/fixtures)
#include "core/Util.h"
#include "hosts/Providers.h"
#include "net/Html.h"
#include <doctest.h>
#include <algorithm>
#include <filesystem>

using namespace cg;

namespace
{
	std::string fixture(const std::string &rel)
	{
		auto b = readFile(std::string(CG_FIXTURES_DIR) + "/" + rel);
		REQUIRE(b);
		return std::string(b->begin(), b->end());
	}
}

TEST_CASE("imgbox parsers")
{
	CHECK(ImgboxProvider::parseCsrfToken(fixture("imgbox/home.html")) == "FIXTURE_CSRF");
	const auto g = ImgboxProvider::parseTokenResponse(fixture("imgbox/token_generate.json"), true);
	CHECK(g.galleryUrl == "https://imgbox.com/g/anUEP6BEAU");
	CHECK(g.editUrl == "https://imgbox.com/upload/edit/964742740/FIXTURE_TOKEN_SECRET");
	CHECK(g.extra["gallery_secret"] == "FIXTURE_GALLERY_SECRET");
	CHECK_THROWS_AS(ImgboxProvider::parseTokenResponse(R"({"ok":true})", true), HostError);

	const auto img = ImgboxProvider::parseUploadResponse(fixture("imgbox/upload_process.json"));
	CHECK(img.imageUrl == "https://images4.imgbox.com/16/75/fZteTWGt_o.png");
	CHECK(img.thumbUrl == "https://thumbs4.imgbox.com/16/75/fZteTWGt_t.png");
	CHECK(img.pageUrl == "https://imgbox.com/fZteTWGt");
	try
	{
		ImgboxProvider::parseUploadResponse("{\"files\":[{\"name\":\"x.jpg\"}]}\n");
		FAIL("no exception");
	}
	catch (const HostError &err)
	{
		CHECK(err.message().find("response: {\"files\":[{\"name\":\"x.jpg\"}]}") != std::string::npos); // the log shows what the host said
	}
	const std::string full = R"({"files":[{"error":"Gallery size limit reached (500 images).","error_code":199,"url":"","name":"a.jpg","size":9}]})";
	CHECK(ImgboxProvider::galleryFull(full));
	CHECK_FALSE(ImgboxProvider::galleryFull(fixture("imgbox/upload_process.json")));
	try
	{
		ImgboxProvider::parseUploadResponse(full);
		FAIL("no exception");
	}
	catch (const HostError &err)
	{
		CHECK(err.kind() == HostError::Kind::Rejected);
		CHECK(err.message() == "Imgbox: Gallery size limit reached (500 images).");
	}

	const auto e = ImgboxProvider::parseGalleryPage(fixture("imgbox/gallery.html"));
	REQUIRE(e.size() == 2);
	CHECK(e[0].first == "https://imgbox.com/fZteTWGt");
	CHECK(e[1].second == "https://thumbs4.imgbox.com/63/ef/0lDwn03p_b.png");
	CHECK(ImgboxProvider::parseImagePage(fixture("imgbox/image_page.html")) == "https://images4.imgbox.com/16/75/fZteTWGt_o.png");
}

TEST_CASE("imagebam parsers")
{
	CHECK(ImageBamProvider::parseCsrfToken(fixture("imagebam/home.html")) == "FIXTURE_CSRF");
	const std::string html = fixture("imagebam/upload_complete.html");
	const auto e = ImageBamProvider::parseMediaList(html);
	REQUIRE(e.size() == 2);
	CHECK(e[0].duid == "ME1EJAEQ"); // newest first
	CHECK(e[0].title == "test2.png");
	CHECK(e[0].pageUrl == "https://imagebam.com/view/ME1EJAEQ");
	CHECK(e[0].thumbUrl == "https://thumbs5.imagebam.com/13/2e/6c/ME1EJAEQ_t.png");
	CHECK(e[1].title == "test1.png");
	CHECK(ImageBamProvider::parseGalleryLink(html) == "https://imagebam.com/view/GAIRWJ");
	CHECK(ImageBamProvider::parseImagePage(fixture("imagebam/image_page.html")) == "https://images5.imagebam.com/da/7c/1f/ME1EJAEP_o.png");
	CHECK_FALSE(ImageBamProvider::isInterstitial(fixture("imagebam/image_page.html")));
	const std::string inter = fixture("imagebam/image_page_interstitial.html");
	CHECK(ImageBamProvider::isInterstitial(inter));
	CHECK(ImageBamProvider::parseImagePage(inter).empty());
}

TEST_CASE("pixhost parsers")
{
	const auto img = PixhostProvider::parseUploadResponse(fixture("pixhost/upload.json"));
	CHECK(img.pageUrl == "https://pixhost.to/show/7744/822669372_test1.png");
	CHECK(img.thumbUrl == "https://t3.pixhost.to/thumbs/7744/822669372_test1.png");
	CHECK(img.deleteOrEditUrl == "https://pixhost.to/manage/FIXTURE");
	CHECK_THROWS_AS(PixhostProvider::parseUploadResponse("{}"), HostError);
	CHECK(PixhostProvider::parseShowPage(fixture("pixhost/show.html")) == "https://img3.pixhost.to/images/7744/822669372_test1.png");
}

TEST_CASE("catbox parsers")
{
	const auto img = CatboxProvider::parseUploadResponse(fixture("catbox/upload.txt"));
	CHECK(img.imageUrl == "https://files.catbox.moe/fixture123.png");
	CHECK(img.pageUrl.empty());
	CHECK(img.thumbUrl.empty());
	CHECK(img.deleteOrEditUrl.empty());

	auto kindOf = [](const std::string &body)
	{
		try
		{
			CatboxProvider::parseUploadResponse(body);
		}
		catch (const HostError &e)
		{
			return e.kind();
		}
		return HostError::Kind::Network;
	};
	CHECK(kindOf("") == HostError::Kind::Transient);
	CHECK(kindOf(fixture("catbox/error.txt")) == HostError::Kind::Rejected);
	CHECK(kindOf(fixture("catbox/too_large.txt")) == HostError::Kind::TooLarge);
	CHECK(kindOf("Invalid uploader") == HostError::Kind::Transient);
	CHECK(kindOf("No files given.") == HostError::Kind::FormatChanged);
	CHECK(kindOf("https://files.catbox.moe/a.png\nhttps://files.catbox.moe/b.png") == HostError::Kind::Rejected);
}

TEST_CASE("HTML walk keeps document order and copes with deep nesting")
{
	std::string html = "<html><body><a id=1><a id=2></a></a><p><a id=3></a></p>";
	for (int i = 0; i < 300; ++i)
	{
		html += "<div>";
	}
	html += "<a id=4>deep</a>";
	HtmlDocument doc(html);
	std::vector<std::string> ids;
	for (const auto &n : doc.root().findAll([](const HtmlDocument::Node &n) { return n.tag() == "a"; }))
	{
		ids.push_back(n.attr("id"));
	}
	CHECK(ids == std::vector<std::string>{"1", "2", "3", "4"});
	CHECK(doc.root().findFirst([](const HtmlDocument::Node &n) { return n.attr("id") == "4"; }).text().find("deep") != std::string::npos);
}

TEST_CASE("type rejections are recognised for every provider")
{
	CHECK(isTypeRejection("pixhost: photo.webp: type .webp not accepted"));
	CHECK(isTypeRejection("File type not allowed."));
	CHECK(isTypeRejection("Unsupported file type"));
	CHECK_FALSE(isTypeRejection("rate limited (HTTP 429); retry later"));
	CHECK_FALSE(isTypeRejection("file too large for this host (HTTP 413)"));
}

TEST_CASE("HTTP client refuses non-web links")
{
	HttpSession http;
	const HttpResponse r = http.get("file:///etc/hostname");
	CHECK(r.networkFailed());
	CHECK(r.body.empty());
	const std::string dir = (std::filesystem::temp_directory_path() / ("cg-http-" + newUuid())).string();
	REQUIRE(makeDirs(dir));
	const HttpResponse f = http.getToFile("file:///etc/hostname", joinPath(dir, "x"));
	CHECK(f.networkFailed());
	CHECK(fileSize(joinPath(dir, "x")) <= 0);
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}

TEST_CASE("HTTP rate limiting is retryable")
{
	HttpResponse r;
	r.status = 429;
	r.url = "https://example.invalid/upload";
	const HostError e = errorFromHttp("test", r);
	CHECK(e.kind() == HostError::Kind::Transient);
	CHECK(e.message().find("429") != std::string::npos);
}

TEST_CASE("catbox stores video parts only")
{
	ProviderRegistry registry;
	const HostProvider *p = registry.get("catbox");
	REQUIRE(p);
	CHECK(registry.videoHost() == p);
	CHECK(p->id() == kVideoHostId);
	CHECK(p->displayName() == "Catbox");
	CHECK_FALSE(p->supportsGalleries());
	CHECK_FALSE(p->storesPhotos());
	CHECK(p->maxFileSize() == 190 * 1024 * 1024 + 1024);
	CHECK(p->maxParallelUploadsPerHost() == 1);
	CHECK(p->acceptedExtensions() == std::vector<std::string>{"part"});

	const auto photoHosts = registry.photoHostIds();
	CHECK(photoHosts == std::vector<std::string>{"pixhost", "imgbox", "imagebam"});
	CHECK(registry.photoHost("catbox") == nullptr);
	CHECK(registry.photoHost("pixhost") != nullptr);
	CHECK(registry.largestLimit({"imagebam", "catbox"}) == 1'000'000); // Catbox does not raise the photo size limit
}

TEST_CASE("catbox refuses photo files before sending anything")
{
	const std::string dir = (std::filesystem::temp_directory_path() / ("cg-catbox-" + newUuid())).string();
	REQUIRE(makeDirs(dir));
	const std::string photo = joinPath(dir, "photo.jpg");
	REQUIRE(writeFileAtomic(photo, Bytes{0xff, 0xd8, 0xff, 0xd9}));
	CatboxProvider catbox;
	HostError::Kind kind = HostError::Kind::Network;
	try
	{
		catbox.upload(photo, nullptr, {});
	}
	catch (const HostError &e)
	{
		kind = e.kind();
	}
	CHECK(kind == HostError::Kind::Rejected);
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}
