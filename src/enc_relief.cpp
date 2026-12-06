#include "enc_relief.hpp"
#include "gdal_registration.hpp"
#include "noaa.hpp"
#include "terrain.hpp"

#include <cpl_error.h>
#include <gdal_priv.h>
#include <ogr_spatialref.h>
#include <ogrsf_frmts.h>
#include <openssl/sha.h>

#include <array>
#include <cstdlib>
#include <fstream>
#include <stdexcept>

namespace chart {
namespace {

namespace fs = std::filesystem;
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;
constexpr auto maxArchive = 4ULL << 20;
constexpr auto maxExpandedArchive = 20ULL << 20;
constexpr auto maxGridSide = 480;
constexpr float noDepth = -32768.0F;

class EncStaging {
public:
    explicit EncStaging(const fs::path& parent) {
        auto path = (parent / ".enc-XXXXXX").string();
        if (!::mkdtemp(path.data())) throw std::runtime_error("Cannot stage ENC relief");
        path_ = std::move(path);
    }
    ~EncStaging() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    EncStaging(const EncStaging&) = delete;
    EncStaging& operator=(const EncStaging&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

std::string archiveDigest(std::span<const unsigned char> archive) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    if (!SHA256(archive.data(), archive.size(), digest.data())) {
        throw std::runtime_error("Cannot hash ENC relief source");
    }
    std::string key;
    constexpr std::string_view hex = "0123456789abcdef";
    for (const auto byte : digest) {
        key += hex[byte >> 4U];
        key += hex[byte & 15U];
    }
    return key;
}

std::optional<double> encProjection(const fs::path& path, OGRSpatialReference& target, std::stop_token stop) {
    registerGdalDrivers();
    const char* drivers[] = {"S57", nullptr};
    const char* options[] = {"UPDATES=APPLY", nullptr};
    Dataset cell(static_cast<GDALDataset*>(GDALOpenEx(path.c_str(), GDAL_OF_VECTOR, drivers, options, nullptr)),
                 &GDALClose);
    if (!cell) return std::nullopt;
    OGREnvelope coverage;
    const auto addLayer = [&](const char* name, bool coverageOnly) {
        auto* layer = cell->GetLayerByName(name);
        if (!layer) return;
        using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
        while (!stop.stop_requested()) {
            Feature feature(layer->GetNextFeature(), &OGRFeature::DestroyFeature);
            if (!feature) break;
            const auto* geometry = feature->GetGeometryRef();
            if (geometry && !geometry->IsEmpty() && (!coverageOnly || feature->GetFieldAsInteger("CATCOV") == 1)) {
                OGREnvelope extent;
                geometry->getEnvelope(&extent);
                coverage.Merge(extent);
            }
        }
    };
    // Match Experiment 1's local projection origin. Large or antimeridian
    // cells use the regional ETOPO surface instead of this bounded detail pass.
    addLayer("M_COVR", true);
    if (!coverage.IsInit()) {
        for (const auto* name : {"DEPARE", "DRGARE", "LNDARE"}) addLayer(name, false);
    }
    if (stop.stop_requested() || !coverage.IsInit() || coverage.MaxX - coverage.MinX > 4.0 ||
        coverage.MaxY - coverage.MinY > 4.0) return std::nullopt;

    OGRSpatialReference source;
    if (source.SetWellKnownGeogCS("WGS84") != OGRERR_NONE || target.SetWellKnownGeogCS("WGS84") != OGRERR_NONE ||
        target.SetAE((coverage.MinY + coverage.MaxY) * 0.5, (coverage.MinX + coverage.MaxX) * 0.5, 0, 0) != OGRERR_NONE) {
        return std::nullopt;
    }
    source.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    target.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    Transform transform(OGRCreateCoordinateTransformation(&source, &target), &OCTDestroyCoordinateTransformation);
    Bounds extent;
    if (!transform || !transform->TransformBounds(coverage.MinX, coverage.MinY, coverage.MaxX, coverage.MaxY,
                                                    &extent.west, &extent.south, &extent.east, &extent.north, 21) ||
        !extent.valid()) return std::nullopt;
    const auto step = std::max(20.0, std::ceil(std::max(extent.east - extent.west, extent.north - extent.south) /
                                              (maxGridSide - 4)));
    return step <= harbor::maxGridMeters ? std::optional{step} : std::nullopt;
}

bool writeBathymetry(const harbor::Mesh& mesh, const OGRSpatialReference& reference, const fs::path& path,
                     double step, std::stop_token stop) {
    const auto water = harbor::materialCode(harbor::VertexMaterial::water);
    Bounds extent;
    for (const auto& vertex : mesh.vertices) {
        if (vertex.material == water) extent.include({vertex.x, vertex.z});
    }
    if (!extent.valid()) return false;
    const Point origin{extent.west, extent.south};
    const int width = static_cast<int>(std::ceil((extent.east - origin.x) / step)) + 1;
    const int height = static_cast<int>(std::ceil((extent.north - origin.y) / step)) + 1;
    if (width <= 0 || height <= 0 || width > maxGridSide || height > maxGridSide) return false;

    std::vector<float> depths(static_cast<std::size_t>(width) * height, noDepth);
    const auto row = [&](double z) { return (z - origin.y) / step; };
    const auto column = [&](double x) { return (x - origin.x) / step; };
    bool found = false;
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        if (stop.stop_requested()) return false;
        const auto& a = mesh.vertices[mesh.indices[i]];
        const auto& b = mesh.vertices[mesh.indices[i + 1]];
        const auto& c = mesh.vertices[mesh.indices[i + 2]];
        if (a.material != water || b.material != water || c.material != water) continue;

        const double abx = b.x - a.x, abz = b.z - a.z;
        const double acx = c.x - a.x, acz = c.z - a.z;
        const double area = abx * acz - acx * abz;
        if (std::abs(area) < 1e-6) continue;
        const auto [minX, maxX] = std::minmax({a.x, b.x, c.x});
        const auto [minZ, maxZ] = std::minmax({a.z, b.z, c.z});
        const int x0 = static_cast<int>(std::floor(column(minX)));
        const int x1 = std::min(width - 1, static_cast<int>(std::ceil(column(maxX))));
        const int y0 = static_cast<int>(std::floor(row(minZ)));
        const int y1 = std::min(height - 1, static_cast<int>(std::ceil(row(maxZ))));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const double dx = origin.x + x * step - a.x;
                const double dz = origin.y + y * step - a.z;
                const double wb = (dx * acz - dz * acx) / area;
                const double wc = (abx * dz - abz * dx) / area;
                constexpr double tolerance = 1e-5;
                if (wb < -tolerance || wc < -tolerance || wb + wc > 1 + tolerance) continue;
                auto& pixel = depths[static_cast<std::size_t>(y) * width + x];
                const auto elevation = static_cast<float>(a.y + wb * (b.y - a.y) + wc * (c.y - a.y));
                pixel = std::max(pixel, std::min(0.0F, elevation));
                found = true;
            }
        }
    }
    if (!found || stop.stop_requested()) return false;

    auto* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (!driver) throw std::runtime_error("GeoTIFF driver for ENC relief is unavailable");
    const char* options[] = {"COMPRESS=DEFLATE", "PREDICTOR=3", nullptr};
    Dataset raster(driver->Create(path.c_str(), width, height, 1, GDT_Float32, options), &GDALClose);
    double transform[] = {origin.x - step * 0.5, step, 0, -origin.y + step * 0.5, 0, -step};
    auto* band = raster ? raster->GetRasterBand(1) : nullptr;
    if (!band || raster->SetSpatialRef(&reference) != CE_None || raster->SetGeoTransform(transform) != CE_None ||
        band->SetUnitType("m") != CE_None || band->SetNoDataValue(noDepth) != CE_None ||
        band->RasterIO(GF_Write, 0, 0, width, height, depths.data(), width, height, GDT_Float32, 0, 0, nullptr) != CE_None) {
        throw std::runtime_error("Cannot write ENC bathymetry raster");
    }
    CPLErrorReset();
    raster.reset();
    if (CPLGetLastErrorType() >= CE_Failure) throw std::runtime_error("Cannot close ENC bathymetry raster");
    return true;
}

} // namespace

std::optional<ReliefRaster> prepareEncRelief(const fs::path& cacheDirectory, std::string_view cell,
                                             std::stop_token stop) {
    if (cell.size() != 8 || !cell.starts_with("US") || (cell[2] != '5' && cell[2] != '6') ||
        stop.stop_requested()) return std::nullopt;
    const auto id = normalizeNoaaCell(cell);
    const auto source = cacheDirectory / "noaa" / (id + ".zip");
    std::error_code error;
    const auto length = fs::file_size(source, error);
    if (error || !length || length > maxArchive) return std::nullopt;
    std::vector<unsigned char> archive(length);
    std::ifstream input(source, std::ios::binary);
    if (!input.read(reinterpret_cast<char*>(archive.data()), static_cast<std::streamsize>(archive.size())) ||
        input.peek() != std::char_traits<char>::eof() || stop.stop_requested()) return std::nullopt;

    const auto cache = cacheDirectory / "relief-enc-v1";
    const auto target = cache / (id + '-' + archiveDigest(archive) + ".tif");
    if (fs::is_regular_file(target)) {
        registerGdalDrivers();
        const char* drivers[] = {"GTiff", nullptr};
        const Dataset cached(static_cast<GDALDataset*>(GDALOpenEx(target.c_str(), GDAL_OF_RASTER,
                                                                  drivers, nullptr, nullptr)), &GDALClose);
        if (cached && cached->GetRasterCount() == 1 && cached->GetSpatialRef()) return ReliefRaster{target};
    }
    fs::create_directories(cache);
    const EncStaging temporary(cache);
    const auto stagedZip = temporary.path() / source.filename();
    std::ofstream copy(stagedZip, std::ios::binary);
    copy.exceptions(std::ios::badbit | std::ios::failbit);
    copy.write(reinterpret_cast<const char*>(archive.data()), static_cast<std::streamsize>(archive.size()));
    copy.close();
    const auto paths = extractEncArchive(stagedZip, temporary.path() / "contents", stop, maxExpandedArchive);
    const auto base = std::ranges::find_if(paths, [&](const fs::path& path) { return path.stem() == id; });
    if (base == paths.end()) return std::nullopt;

    OGRSpatialReference projection;
    const auto step = encProjection(*base, projection, stop);
    if (!step || stop.stop_requested()) return std::nullopt;
    const auto mesh = harbor::buildTerrain(*base, *step);
    const auto output = temporary.path() / "bathymetry.tif";
    if (!stop.stop_requested() && writeBathymetry(mesh, projection, output, *step, stop) && !stop.stop_requested()) {
        fs::rename(output, target);
        return ReliefRaster{target};
    }
    return std::nullopt;
}

} // namespace chart
