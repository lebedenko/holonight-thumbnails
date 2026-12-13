#include <QBuffer>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageWriter>
#include <QTemporaryDir>

#include <gtest/gtest.h>
#include <holonight_thumbnails/cache.h>
#include <thread>
#include <vector>

#ifdef THUMBNAILS_ISOLATED_TEST
#include <holonight_thumbnails/isolated.h>
#endif
using namespace HolonightThumbnails;

namespace {

class CacheTest : public ::testing::Test {
 public:
  QTemporaryDir home;
  QByteArray prior = qgetenv("XDG_CACHE_HOME");
  bool hadPrior = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
  QString source;
  Request request;
  std::atomic_bool cancelled{false};

 protected:
  void SetUp() override {
#ifdef THUMBNAILS_ISOLATED_TEST
    if (QString::fromUtf8(THUMBNAILS_TEST_RUNTIME).isEmpty()) {
      GTEST_SKIP() << "Explicit native runtime required";
    }
#endif
    ASSERT_TRUE(home.isValid());
    qputenv("XDG_CACHE_HOME", home.path().toUtf8());
    source = home.filePath("source.png");
    QFile file(source);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write("source", 6), 6);
    file.close();
    request = {
        .uri = QUrl::fromLocalFile(source),
        .modified = QFileInfo(source).lastModified(),
        .size = QFileInfo(source).size(),
        .required = {100, 100},
    };
  }

  void TearDown() override {
    if (hadPrior) {
      qputenv("XDG_CACHE_HOME", prior);
    } else {
      qunsetenv("XDG_CACHE_HOME");
    }
  }

#ifdef THUMBNAILS_ISOLATED_TEST
  static std::optional<QImage> lookup(const Request& request, const std::atomic_bool& cancelled,
                                      const StageCallback& stage = {}) {
#ifdef THUMBNAILS_TRANSACTION_TEST
    QByteArray captured("source");
    QBuffer source(&captured);
    source.open(QIODevice::ReadOnly);
    const HolonightImages::Limits limits{.inputBytes = 32 * 1024 * 1024,
                                         .sourcePixels = 1048576,
                                         .sourceExtent = 1024,
                                         .decodedBytes = 32 * 1024 * 1024,
                                         .metadataBytes = 1048576,
                                         .tiffMetadataBytes = 1048576,
                                         .metadataRecords = 4096};
    auto transaction =
        HolonightImages::IsolatedClient(QString::fromUtf8(THUMBNAILS_TEST_RUNTIME))
            .sourceTransaction(source, limits, cancelled,
                               [&](const HolonightImages::Inspection&, HolonightImages::SourceTransaction& session) {
                                 HolonightImages::DecodeResult selected;
                                 auto image = lookupIsolated(request, session, cancelled, stage);
                                 if (image) {
                                   selected.image = std::move(*image);
                                 }
                                 return selected;
                               });
    IsolatedLookup result;
    result.runtime = transaction.runtime;
    result.diagnostic = transaction.diagnostic;
    if (transaction.result && !transaction.result->image.isNull()) {
      result.image = transaction.result->image;
    }
#else
    auto result = lookupIsolated(request, HolonightImages::IsolatedClient(QString::fromUtf8(THUMBNAILS_TEST_RUNTIME)),
                                 cancelled, stage);
#endif
    EXPECT_TRUE(result.runtime == HolonightImages::RuntimeStatus::Success ||
                result.runtime == HolonightImages::RuntimeStatus::Cancelled)
        << result.diagnostic.toStdString();
    return result.image;
  }
#endif
  static QImage image(int width = 128, int height = 128) {
    QImage value(width, height, QImage::Format_ARGB32);
    value.fill(Qt::red);
    return value;
  }

  void external(const QImage& pixels, int tier = 128) const {
    const auto path = cachePath(request.uri, tier);
    ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath()));
    ASSERT_TRUE(pixels.save(path, "PNG"));
  }
};

TEST_F(CacheTest, SelectsFreedesktopTiersAndUriHash) {
  EXPECT_EQ(tierForSize({1, 1}), 128);
  EXPECT_EQ(tierForSize({129, 1}), 256);
  EXPECT_EQ(tierForSize({257, 1}), 512);
  EXPECT_EQ(tierForSize({513, 1}), 1024);
  EXPECT_FALSE(tierForSize({1025, 1}));
  const auto digest =
      QCryptographicHash::hash(request.uri.toString(QUrl::FullyEncoded).toUtf8(), QCryptographicHash::Md5).toHex();
  EXPECT_TRUE(cachePath(request.uri, 128).endsWith("/thumbnails/normal/" + QString::fromLatin1(digest) + ".png"));
  const auto redundant = QUrl::fromLocalFile(home.filePath("folder/../source.png"));
  EXPECT_EQ(cachePath(redundant, 128), cachePath(request.uri, 128));
}

TEST_F(CacheTest, StoresAndReadsWithPrivatePermissions) {
  ASSERT_TRUE(store(request, image(), cancelled));
  auto found = lookup(request, cancelled);
  ASSERT_TRUE(found);
  EXPECT_EQ(found->pixelColor(0, 0), QColor(Qt::red));
  EXPECT_EQ(found->text("Thumb::Size"), QString::number(request.size));
  EXPECT_EQ(found->text("Files::OrientationPolicy"), "applied-v1");
  EXPECT_EQ(QFileInfo(cachePath(request.uri, 128)).permissions() & QFileDevice::ReadGroup, 0);
  EXPECT_EQ(QFileInfo(cachePath(request.uri, 128)).permissions() & QFileDevice::ReadOther, 0);
}

TEST_F(CacheTest, ReusesExternalRasterWithStandardMetadata) {
  auto pixels = image();
  pixels.setText("Thumb::URI", request.uri.toString(QUrl::FullyEncoded));
  pixels.setText("Thumb::MTime", QString::number(request.modified.toSecsSinceEpoch()));
  external(pixels);
  EXPECT_TRUE(lookup(request, cancelled));
  request.modified = request.modified.addSecs(1);
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, RejectsCorruptUndersizedAndMismatchedEntries) {
  ASSERT_TRUE(store(request, image(), cancelled));
  request.required = {129, 129};
  EXPECT_FALSE(lookup(request, cancelled));
  request.required = {100, 100};
  request.size++;
  EXPECT_FALSE(lookup(request, cancelled));
  request.size--;
  QFile file(cachePath(request.uri, 128));
  ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
  ASSERT_EQ(file.write("bad", 3), 3);
  file.close();
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, RejectsOversizedPngBeforeDecode) {
  auto pixels = image(129, 100);
  pixels.setText("Thumb::URI", request.uri.toString(QUrl::FullyEncoded));
  pixels.setText("Thumb::MTime", QString::number(request.modified.toSecsSinceEpoch()));
  external(pixels);
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, ChecksStrongerHoloNightModificationTime) {
  ASSERT_TRUE(store(request, image(), cancelled));
  request.modified = request.modified.addMSecs(1);
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, RequiresSvgPolicyAndRejectsWrongLegacyPolicy) {
  request.kind = Kind::Svg;
  auto pixels = image();
  pixels.setText("Thumb::URI", request.uri.toString(QUrl::FullyEncoded));
  pixels.setText("Thumb::MTime", QString::number(request.modified.toSecsSinceEpoch()));
  external(pixels);
  EXPECT_FALSE(lookup(request, cancelled));
  pixels.setText("Files::SvgPolicy", "self-contained-static-v1");
  external(pixels);
  EXPECT_TRUE(lookup(request, cancelled));
  pixels.setText("Files::OrientationPolicy", "other");
  external(pixels);
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, SvgRevisionRequiresAnExactMatchWhenRequested) {
  request.kind = Kind::Svg;
  ASSERT_TRUE(store(request, image(), cancelled));
  request.revision = "first";
  EXPECT_FALSE(lookup(request, cancelled));
  ASSERT_TRUE(store(request, image(), cancelled));
  EXPECT_TRUE(lookup(request, cancelled));
  request.revision = "second";
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, ValidatedRasterRequiresAnExactRevision) {
  ASSERT_TRUE(store(request, image(), cancelled));
  request.kind = Kind::ValidatedRaster;
  EXPECT_FALSE(lookup(request, cancelled));
  request.revision = "first";
  EXPECT_FALSE(lookup(request, cancelled));
  ASSERT_TRUE(store(request, image(), cancelled));
  EXPECT_TRUE(lookup(request, cancelled));
  request.revision = "second";
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, CancellationAtCommitKeepsPreviousImage) {
  ASSERT_TRUE(store(request, image(), cancelled));
  auto blue = image();
  blue.fill(Qt::blue);
  EXPECT_FALSE(store(request, blue, cancelled, [&](Stage stage) {
    if (stage == Stage::BeforeCommit) {
      cancelled.store(true);
    }
  }));
  cancelled.store(false);
  auto found = lookup(request, cancelled);
  ASSERT_TRUE(found);
  EXPECT_EQ(found->pixelColor(0, 0), QColor(Qt::red));
}

TEST_F(CacheTest, ConcurrentStoresLeaveReadableEntry) {
  std::vector<std::thread> writers;
  writers.reserve(8);
  for (int i = 0; i < 8; ++i) {
    writers.emplace_back([&, i] {
      auto pixels = image();
      pixels.fill(i % 2 ? Qt::red : Qt::blue);
      store(request, pixels, cancelled);
    });
  }
  for (auto& writer : writers) {
    writer.join();
  }
  auto found = lookup(request, cancelled);
  ASSERT_TRUE(found);
  EXPECT_TRUE(found->pixelColor(0, 0) == QColor(Qt::red) || found->pixelColor(0, 0) == QColor(Qt::blue));
}

TEST_F(CacheTest, WriteFailureIsMiss) {
  const auto thumbnails = home.filePath("thumbnails");
  QFile blocker(thumbnails);
  ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
  blocker.close();
  EXPECT_FALSE(store(request, image(), cancelled));
  EXPECT_FALSE(lookup(request, cancelled));
}

TEST_F(CacheTest, DoesNotThumbnailTheCacheItself) {
  request.uri = QUrl::fromLocalFile(home.filePath("thumbnails/normal/a.png"));
  EXPECT_FALSE(store(request, image(), cancelled));
}

}  // namespace

TEST_F(CacheTest, SelectedWriterPreservesPixelsColorAndMetadata) {
  for (const auto kind : {Kind::Raster, Kind::Svg}) {
    for (const bool texture : {false, true}) {
      request.kind = kind;
      auto pixels = image();
      if (texture) {
        for (int line = 0; line < pixels.height(); ++line) {
          for (int column = 0; column < pixels.width(); ++column) {
            pixels.setPixel(column, line, qRgba(column * 13 % 256, line * 7 % 256, (column + line) % 256, 128));
          }
        }
      }
      pixels.setColorSpace(QColorSpace::SRgb);
      pixels.setText(QStringLiteral("Test::Preserved"), QStringLiteral("value"));
      ASSERT_TRUE(store(request, pixels, cancelled));
      QFile file(cachePath(request.uri, 128));
      ASSERT_TRUE(file.open(QIODevice::ReadOnly));
      const auto actual = file.readAll();
      QImage decoded;
      ASSERT_TRUE(decoded.loadFromData(actual, "PNG"));
      EXPECT_EQ(decoded.convertToFormat(QImage::Format_RGBA8888), pixels.convertToFormat(QImage::Format_RGBA8888));
      EXPECT_EQ(decoded.colorSpace(), pixels.colorSpace());
      EXPECT_EQ(decoded.text(QStringLiteral("Test::Preserved")), QStringLiteral("value"));
      ASSERT_TRUE(lookup(request, cancelled));
      QByteArray expected;
      QBuffer buffer(&expected);
      ASSERT_TRUE(buffer.open(QIODevice::WriteOnly));
      if (texture && kind == Kind::Raster) {
        QImageWriter writer(&buffer, "PNG");
        writer.setCompression(11);
        ASSERT_TRUE(writer.write(decoded));
      } else {
        ASSERT_TRUE(decoded.save(&buffer, "PNG"));
      }
      EXPECT_EQ(actual, expected);
    }
  }
}
