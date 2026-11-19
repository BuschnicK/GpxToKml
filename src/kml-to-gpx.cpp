#include <SDKDDKVer.h>

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <numbers>
#include <span>
#include <sstream>
#include <string_view>
#include <string>
#include <syncstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "boost/algorithm/string/case_conv.hpp"
#include "boost/algorithm/string/trim.hpp"
#include "boost/asio.hpp"
#include "boost/asio/connect.hpp"
#include "boost/asio/ip/tcp.hpp"
#include "boost/beast/core.hpp"
#include "boost/beast/http.hpp"
#include "boost/beast/version.hpp"
#include "boost/filesystem.hpp"
#include "boost/format.hpp"
#include "boost/json.hpp"
#include "boost/lexical_cast.hpp"
#include "boost/nowide/args.hpp"
#include "boost/nowide/filesystem.hpp"
#include "boost/nowide/fstream.hpp"
#include "boost/nowide/iostream.hpp"
#include "boost/program_options.hpp"
#include "boost/regex.hpp"
#include "boost/thread/thread.hpp"
#include "tinyxml2/tinyxml2.h"

namespace {

struct Coordinate {
  double lat = 0;
  double lon = 0;
  double alt = 0;
  double timestamp = 0;  // In ms since the epoch.
};

using Coordinates = std::vector<Coordinate>;

struct PairHash {
 public:
  template <typename T, typename U>
  std::size_t operator()(const std::pair<T, U>& x) const {
    return std::hash<T>()(x.first) ^ std::hash<U>()(x.second);
  }
};

using LookupCache = std::unordered_map<std::pair<double, double>, double, PairHash>;

double ParseTimestamp(const std::string_view text) {
  std::istringstream time_stream(text.data());
  std::chrono::sys_time<std::chrono::milliseconds> time_point;
  time_stream >> std::chrono::parse("%FT%T%Z", time_point);
  if (time_stream.fail()) {
    throw std::invalid_argument(text.data());
  }
  return static_cast<double>(time_point.time_since_epoch().count());
}

std::string ParseName(const tinyxml2::XMLElement& placemark) {
  const tinyxml2::XMLElement* name = placemark.FirstChildElement("name");
  if (!name) {
    throw std::invalid_argument("Missing name element");
  }
  return name->GetText();
}

std::string NormalizeFilename(const std::string& filename) {
  // List of illegal characters: https://stackoverflow.com/a/31976060
  return boost::algorithm::trim_copy(
      boost::regex_replace(filename, boost::regex(R"([<>:"\/\|\?\*])"), "_"));
}

void WriteCache(Coordinates&& coordinates,
                const boost::filesystem::path& output_dir) {
  std::sort(coordinates.begin(), coordinates.end(),
            [](const Coordinate& lhs, const Coordinate& rhs) {
              return std::tie(lhs.lat, lhs.lon) < std::tie(rhs.lat, rhs.lon);
            });
  coordinates.erase(
      std::unique(coordinates.begin(), coordinates.end(),
                  [](const Coordinate& lhs, const Coordinate& rhs) {
                    return lhs.lat == rhs.lat && lhs.lon == rhs.lon;
                  }),
      coordinates.end());
  std::stringstream filename;
  const boost::filesystem::path output_path = output_dir / "cache.csv";
  std::osyncstream(boost::nowide::cout)
      << "Writing: " << output_path << std::endl;
  std::ofstream file(output_path.string().data());
  for (const Coordinate& coordinate : coordinates) {
    file << std::setprecision(std::numeric_limits<double>::max_digits10)
         << std::scientific << coordinate.lat << " "
         << std::setprecision(std::numeric_limits<double>::max_digits10)
         << std::scientific << coordinate.lon << " "
         << std::setprecision(std::numeric_limits<double>::max_digits10)
         << std::scientific << coordinate.alt
         << "\n";
  }
}

LookupCache LoadCache(const boost::filesystem::path& output_dir) {
  LookupCache cache; 
  std::ifstream file((output_dir / "cache.csv").string().data());
  double lat, lon, alt;
  while (file >> lat >> lon >> alt) {
    cache[std::make_pair(lat, lon)] = alt;
  }
  return cache;
}

void WriteFile(const std::string_view name,
               const Coordinates& coordinates,
               const boost::filesystem::path& output_dir) {
  std::stringstream filename;
  filename << name << ".gpx";
  const boost::filesystem::path output_path =
      output_dir / NormalizeFilename(filename.str());
  /* if (boost::filesystem::exists(output_path)) {
    throw std::invalid_argument(
        boost::str(boost::format("Output file already exists, skipping \"%s\"") % output_path.string()));
  }*/
  std::osyncstream(boost::nowide::cout) << "  Writing: " << output_path << std::endl;
  std::shared_ptr<FILE> file(
      boost::nowide::fopen(output_path.string().data(), "w"), fclose);

  tinyxml2::XMLDocument xml_doc;
  xml_doc.InsertEndChild(xml_doc.NewDeclaration());

  tinyxml2::XMLElement* gpx = xml_doc.NewElement("gpx");
  gpx->SetAttribute("version", "1.1");
  gpx->SetAttribute("creator", "BuschnicK");
  gpx->SetAttribute("xmlns", "http://www.topografix.com/GPX/1/1");

  tinyxml2::XMLElement* metadata = gpx->InsertNewChildElement("metadata");
  tinyxml2::XMLElement* metatime = metadata->InsertNewChildElement("time");
  const std::size_t timepos = name.find(" ");
  if (timepos == std::string::npos) {
    throw std::invalid_argument(boost::str(
        boost::format("Couldn't find date prefix in \"%s\"") % name));
  }
  std::tm tm = {};
  std::stringstream ss(name.substr(0, timepos).data());
  ss >> std::get_time(&tm, "%Y-%m-%d");
  metatime->SetText(std::format("{:%Y-%m-%dT%H:%M:%SZ}",
                  std::chrono::system_clock::from_time_t(std::mktime(&tm)))
          .data());

  // https://www.topografix.com/GPX/1/1/#type_trkType
  tinyxml2::XMLElement* trk = gpx->InsertNewChildElement("trk");
  tinyxml2::XMLElement* trkname = trk->InsertNewChildElement("name");
  trkname->SetText(name.data());
  tinyxml2::XMLElement* trkseg = trk->InsertNewChildElement("trkseg");
  for (const Coordinate& coordinate : coordinates) {
    tinyxml2::XMLElement* trkpt = trkseg->InsertNewChildElement("trkpt");
    trkpt->SetAttribute(
        "lat", boost::lexical_cast<std::string>(coordinate.lat).data());
    trkpt->SetAttribute(
        "lon", boost::lexical_cast<std::string>(coordinate.lon).data());
    if (coordinate.alt) {
      tinyxml2::XMLElement* ele = trkpt->InsertNewChildElement("ele");
      ele->SetText(boost::lexical_cast<std::string>(coordinate.alt).data());
    }
    if (coordinate.timestamp) {
      tinyxml2::XMLElement* time = trkpt->InsertNewChildElement("time");
      time->SetText(
          std::format(
              "{:%Y-%m-%dT%H:%M:%SZ}",
              std::chrono::system_clock::time_point(
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::duration<double>(
                                  coordinate.timestamp / 1000.0))))
              .data());
    }
  }

  xml_doc.InsertEndChild(gpx);
  if (xml_doc.SaveFile(file.get()) != tinyxml2::XML_SUCCESS) {
    throw std::invalid_argument(
        boost::str(boost::format("Failed writing to: \"%s\"") % output_path));
  }
}

std::string ReadElevation(const std::span<const Coordinate> coordinates) {
  boost::beast::http::response<boost::beast::http::dynamic_body> response;
  boost::asio::io_context io_context;
  boost::asio::ip::tcp::resolver resolver(io_context);
  boost::beast::tcp_stream stream(io_context);
  stream.connect(resolver.resolve("localhost", "5000"));
  boost::beast::http::request<boost::beast::http::string_body> request{
      boost::beast::http::verb::get, "", 11};
  request.set(boost::beast::http::field::host, "localhost");
  boost::beast::flat_buffer buffer;
  std::ostringstream request_string;
  request_string << "/v1/global?locations=";
  for (const Coordinate& coordinate : coordinates) {
    request_string << coordinate.lat << "," << coordinate.lon << "|";
  }
  request.target(request_string.str());
  boost::beast::http::write(stream, request);
  boost::beast::http::read(stream, buffer, response);
  boost::beast::error_code error_code;
  stream.socket().shutdown(boost::asio::ip::tcp::socket::shutdown_both,
                           error_code);
  if (error_code.failed()) {
    throw std::invalid_argument(error_code.message());
  }
  if (response.result() != boost::beast::http::status::ok) {
    throw std::invalid_argument(
        boost::str(boost::format("The server returned an error status: %s") %
                   response.result()));
  }
  return boost::beast::buffers_to_string(response.body().data());
}

void AnnotateElevation(const std::string_view json_string,
                       const std::span<Coordinate> coordinates) {
  const boost::json::value json = boost::json::parse(json_string);
  if (json.at("status") != "OK") {
    throw std::invalid_argument(boost::str(
        boost::format("The server returned an error status: \n%s") % json_string));     
  }
  const boost::json::value results = json.at("results");
  if (!results.is_array() || results.as_array().size() != coordinates.size()) {
    throw std::invalid_argument(
        boost::str(boost::format("Unexpected number of results: \n%s") %
                   json_string));
  }
  for (int i = 0; i < coordinates.size(); ++i) {
    coordinates[i].alt =
        results.as_array().at(i).as_object().at("elevation").as_double();
  }
}

// https://www.opentopodata.org/ must be running in docker:
/*
docker run --rm -it --volume "D:/OpenTopoData/:/app/data/:ro" -e N_UWSGI_THREADS=12 -e CONFIG_PATH="/app/data/opentopodata/config.yaml" -p 5000:5000 opentopodata sh -c "/usr/bin/supervisord -c /app/docker/supervisord.conf"
*/
void BackfillElevation(Coordinates& coordinates, const LookupCache& cache) {
  if (coordinates.empty()) {
    return;
  }
  if (coordinates[0].alt) {
    return;
  }
  if (!cache.empty()) {
    for (Coordinate& coordinate : coordinates) {
      coordinate.alt = cache.at(std::make_pair(coordinate.lat, coordinate.lon));
    }
    return;
  }
  constexpr int batch_size = 1000;
  for (int batch = 0; batch < coordinates.size() / batch_size + 1; ++batch) {
    for (int retry = 0;; ++retry) {
      try {
        const std::span<Coordinate> coordinates_batch(
            coordinates.begin() + batch * batch_size,
            coordinates.begin() +
                std::min<size_t>((batch + 1) * batch_size, coordinates.size()));
        const std::string json_string = ReadElevation(coordinates_batch);
        AnnotateElevation(json_string, coordinates_batch);
        break;
      } catch (const std::exception& error) {
        std::osyncstream(boost::nowide::cerr)
            << "Retryable error (" << retry << "): " << error.what() << std::endl;
        if (retry > 20) {
          throw;
        }
        Sleep(5000 + (rand() % 5000));
      }
    }
  }
}

void ParseCoordinatesFromLinestring(const tinyxml2::XMLElement& linestring,
                      Coordinates& coordinates, const std::string& name) {
  const tinyxml2::XMLElement* xml_coordinates =
      linestring.FirstChildElement("coordinates");
  if (!xml_coordinates) {
    throw std::invalid_argument(boost::str(
        boost::format("Missing coordinates element in \"%s\"") % name));
  }
  const char* text_coordinates = xml_coordinates->GetText();
  if (!text_coordinates) {
    throw std::invalid_argument(boost::str(
        boost::format("Missing coordinates value in \"%s\"") % name));
  }
  Coordinate coordinate;
  int characters_consumed = 0;
  while (sscanf_s(text_coordinates, "%lf,%lf,%lf%n", &coordinate.lon,
                  &coordinate.lat, &coordinate.alt,
                  &characters_consumed) == 3) {
    coordinates.push_back(coordinate);
    text_coordinates += characters_consumed;
  }
}

// Computes the length of all gaps in the assumed to be continuous set of
// linestrings. Does *not* treat them as a closed loop, so we exclude the
// connection between the end of the final one and beginning of the first.
double ComputeLength(const std::span<const Coordinates> linestrings,
                     const std::span<const int> path) {
  double length = 0;
  const int count = static_cast<int>(path.size());
  for (int i = 1; i < count; ++i) {
    const Coordinate& end = linestrings[path[i - 1]].back();
    const Coordinate& start = linestrings[path[i]].front();
    double delta_lat = end.lat - start.lat;
    delta_lat *= delta_lat;
    double delta_lon = end.lon - start.lon;
    delta_lon *= delta_lon;
    length += delta_lat + delta_lon;
  }
  return length;
}

double ToRadians(const double angle) {
  return angle * (std::numbers::pi / 180);
}

double ToDegrees(const double angle) {
  return angle * (180 / std::numbers::pi);
}

// Computes the Haversine distance between two GPS locations in meters.
// https://en.wikipedia.org/wiki/Haversine_formula
// Validation example:
// const double d = HaversineDistance(Coordinate{.lat = 38.898, .lon = -77.037},
//                                    Coordinate{.lat = 48.858, .lon = 2.294});
// 6161.6 km
double HaversineDistance(const Coordinate& lhs, const Coordinate& rhs) {
  const double kEarthRadius = 6371;

  const double delta_lat = ToRadians(rhs.lat - lhs.lat);
  const double delta_lon = ToRadians(rhs.lon - lhs.lon);

  const double lat1 = ToRadians(lhs.lat);
  const double lat2 = ToRadians(rhs.lat);

  const double a = pow(sin(delta_lat / 2), 2) +
                   cos(lat1) * cos(lat2) * pow(sin(delta_lon / 2), 2);

  const double c = 2 * atan2(sqrt(a), sqrt(1 - a));
  const double d = kEarthRadius * c;
  return d * 1000;
}

// Validation example:
// const double bearing = Bearing(Coordinate{.lat = 38.898, .lon = -77.037},
//                                Coordinate{.lat = 48.858, .lon = 2.294});
// 51.8° NE
double Bearing(const Coordinate& lhs, const Coordinate& rhs) {
  const double lat1 = ToRadians(lhs.lat);
  const double lat2 = ToRadians(rhs.lat);
  const double delta_lon = ToRadians(rhs.lon - lhs.lon);
  const double x = sin(delta_lon) * cos(lat2);
  const double y =
      cos(lat1) * sin(lat2) - sin(lat1) * cos(lat2) * cos(delta_lon);
  return std::fmod(ToDegrees(atan2(x, y)) + 360, 360);
}

// Computes the transition cost of moving from linestring "from" to "to".
// A meter in distance is one cost unit. A 180° turn adds 200 points penalty.
double TransitionCost(const Coordinates& from, const Coordinates& to) {
  assert(from.size() >= 2);
  assert(to.size() >= 2);
  const Coordinate& start = to.front();
  const Coordinate& end = from.back();
  const double delta_elevation = start.alt - end.alt;
  const double distance = HaversineDistance(start, end);
  const double bearing_start = Bearing(to.front(), *(to.begin() + 1));
  const double bearing_end = Bearing(*(from.rbegin() + 1), from.back());
  const double delta_bearing =
      abs(fmod((bearing_start - bearing_end + 180), 360) - 180);
  return distance + abs(delta_elevation) + (delta_bearing / 180.0) * 200;
}

// Held-Karp Bitmask Dynamic Programming solution to the Asymmetric Open
// Traveling Salesperson Problem. Should work well for up to ~20 track segments.
std::vector<int> FindOptimalPath(const std::vector<double>& transition_costs) {
  const int n = static_cast<int>(sqrt(transition_costs.size()));

  const double kInfinity = std::numeric_limits<double>::infinity();
  const int num_masks = 1 << n;
  const int full_mask = num_masks - 1;

  // Flat 1D arrays for cache locality: index = mask * n + last_node
  std::vector<double> dp(static_cast<size_t>(num_masks) * n, kInfinity);
  std::vector<int> parent(static_cast<size_t>(num_masks) * n, -1);

  // Every track is a valid starting candidate with 0 initial cost
  for (int i = 0; i < n; ++i) {
    dp[(1 << i) * n + i] = 0.0;
  }

  for (int mask = 1; mask < num_masks; ++mask) {
    const size_t base_idx = static_cast<size_t>(mask) * n;
    for (int u = 0; u < n; ++u) {
      if (!(mask & (1 << u))) {
        continue;
      }
      const double curr_cost = dp[base_idx + u];
      if (curr_cost == kInfinity) {
        continue;
      }

      for (int v = 0; v < n; ++v) {
        if (mask & (1 << v)) {
          continue;
        }
        const double edge = transition_costs[u * n + v];
        if (edge == kInfinity) {
          continue;
        }

        const int next_mask = mask | (1 << v);
        const size_t next_idx = static_cast<size_t>(next_mask) * n + v;
        const double new_cost = curr_cost + edge;

        if (new_cost < dp[next_idx]) {
          dp[next_idx] = new_cost;
          parent[next_idx] = u;
        }
      }
    }
  }

  // Find optimal ending track
  double min_total = kInfinity;
  int last_node = -1;
  const size_t full_base = static_cast<size_t>(full_mask) * n;
  for (int i = 0; i < n; ++i) {
    if (dp[full_base + i] < min_total) {
      min_total = dp[full_base + i];
      last_node = i;
    }
  }

  if (last_node == -1 || min_total == kInfinity) {
    throw std::invalid_argument("Couldn't find a solution!");
  }

  // Reconstruct path
  std::vector<int> path;
  path.reserve(n);
  int curr_mask = full_mask;
  int curr = last_node;
  while (curr != -1) {
    path.push_back(curr);
    int prev = parent[static_cast<size_t>(curr_mask) * n + curr];
    curr_mask ^= (1 << curr);
    curr = prev;
  }
  std::reverse(path.begin(), path.end());

  return path;
}

void StitchLinestrings(std::span<Coordinates> linestrings,
                       Coordinates& coordinates) {
  // Unfortunately KML MultiGeometry does not imply an order. So we need to
  // apply a greedy heuristic for sorting line strings in order for them to
  // connect correctly into a single track.
  if (linestrings.empty()) {
    return;
  }
  if (linestrings.size() == 1) {
    coordinates = std::move(linestrings[0]);
    return;
  }

  const int num_tracks = static_cast<int>(linestrings.size());
  std::vector<double> transition_costs(num_tracks * num_tracks);
  for (int i = 0; i < num_tracks; ++i) {
    for (int j = 0; j < num_tracks; ++j) {
      if (i == j) {
        transition_costs[i * num_tracks +j] = std::numeric_limits<double>::max();
        continue;
      }
      // We move from i -> j
      const double transition_cost =
          TransitionCost(linestrings[i], linestrings[j]);
      transition_costs[i * num_tracks + j] = transition_cost;
    }
  }

  // At this point we have the cost matrix computed. Find the optimal path
  // through it.
  const std::vector<int> path = FindOptimalPath(transition_costs);
  for (int index : path) {
    coordinates.insert(coordinates.end(),
                       std::make_move_iterator(linestrings[index].begin()),
                       std::make_move_iterator(linestrings[index].end()));
  }
}

void ParseCoordinatesFromTrack(const tinyxml2::XMLElement& track,
                               Coordinates& coordinates,
                               const std::string& name) {
  // Two parallel arrays: <when> and <gx:coord>. We assume <when> always comes
  // first.
  Coordinates temp;
  for (const tinyxml2::XMLElement* when = track.FirstChildElement("when");
       when != nullptr; when = when->NextSiblingElement("when")) {
    Coordinate coordinate;
    coordinate.timestamp = ParseTimestamp(when->GetText());
    temp.push_back(coordinate);
  }
  int index = 0;
  for (const tinyxml2::XMLElement* where = track.FirstChildElement("gx:coord");
       where != nullptr && index < temp.size();
       where = where->NextSiblingElement("gx:coord"), ++index) {
    Coordinate& coordinate = temp[index];
    assert(coordinate.timestamp != 0);
    if (sscanf_s(where->GetText(), "%lf %lf %lf", &coordinate.lon,
                 &coordinate.lat, &coordinate.alt) != 3) {
      throw std::invalid_argument(where->GetText());
    }
  }
  coordinates.insert(coordinates.end(), std::make_move_iterator(temp.begin()),
                     std::make_move_iterator(temp.end()));
}

void ParseMultiGeometry(const tinyxml2::XMLElement& parent,
                        std::vector<Coordinates>& linestrings,
                        Coordinates& coordinates, const std::string& name) {
  for (const tinyxml2::XMLElement* multigeometry =
          parent.FirstChildElement("MultiGeometry");
       multigeometry != nullptr;
       multigeometry = multigeometry->NextSiblingElement("MultiGeometry")) {
    ParseMultiGeometry(*multigeometry, linestrings, coordinates, name);
  }
  for (const tinyxml2::XMLElement* linestring =
           parent.FirstChildElement("LineString");
       linestring != nullptr;
       linestring = linestring->NextSiblingElement("LineString")) {
    Coordinates linestring_coordinates;
    ParseCoordinatesFromLinestring(*linestring, linestring_coordinates, name);
    linestrings.emplace_back(std::move(linestring_coordinates));
  }
  for (const tinyxml2::XMLElement* multitrack =
           parent.FirstChildElement("gx:MultiTrack");
       multitrack != nullptr;
       multitrack = multitrack->NextSiblingElement("gx:MultiTrack")) {
    for (const tinyxml2::XMLElement* track =
             multitrack->FirstChildElement("gx:Track");
         track != nullptr;
         track = track->NextSiblingElement("gx:Track")) {
      ParseCoordinatesFromTrack(*track, coordinates, name);
    }
  }
  // Parse tracks without a multitrack parent element.
  for (const tinyxml2::XMLElement* track =
           parent.FirstChildElement("gx:Track");
       track != nullptr; track = track->NextSiblingElement("gx:Track")) {
    ParseCoordinatesFromTrack(*track, coordinates, name);
  }
}

void ConvertFile(std::string_view input_file,
                 const boost::filesystem::path& output_dir) {
  // This is necessary to avoid having to deal with TinyXML UTF conversions.
  std::shared_ptr<FILE> file(boost::nowide::fopen(input_file.data(), "rb"),
                             fclose);
  tinyxml2::XMLDocument xml_doc;
  if (xml_doc.LoadFile(file.get()) != tinyxml2::XML_SUCCESS) {
    throw std::invalid_argument(boost::str(
        boost::format("Failed reading XML file %s") % xml_doc.ErrorStr()));
  }
  const tinyxml2::XMLElement* root = xml_doc.FirstChildElement("kml");
  if (!root) {
    throw std::invalid_argument("Missing kml element");
  }
  root = root->FirstChildElement("Document");
  if (!root) {
    throw std::invalid_argument("Missing Document element");
  }
  root = root->FirstChildElement("Folder");
  if (!root) {
    throw std::invalid_argument("Missing Folder element");
  }

  boost::thread_group threads;
  boost::asio::io_service io_service;
  boost::asio::io_service::work work(io_service);
  for (std::size_t i = 0; i < std::thread::hardware_concurrency(); ++i) {
    threads.create_thread(
        boost::bind(&boost::asio::io_service::run, &io_service));
  }

  std::atomic<int> num_processed_successfully = 0;
  std::atomic<int> num_failed = 0;
  std::atomic<int> num_in_progress = 0;
  std::mutex mutex;
  std::mutex cache_mutex;
  std::condition_variable busy;
  Coordinates cache;
//  const LookupCache cache = LoadCache(output_dir);

  for (const tinyxml2::XMLElement* placemark =
           root->FirstChildElement("Placemark");
       placemark != nullptr;
       placemark = placemark->NextSiblingElement("Placemark")) {
    std::unique_lock<std::mutex> lock(mutex);
    // Rate limit the work queue to twice the number of tasks as threads.
    while (num_in_progress >= threads.size() * 2) {
      busy.wait(lock);
    }
    ++num_in_progress;

    io_service.post([placemark, output_dir, &num_processed_successfully,
                     &num_failed, &num_in_progress, &busy, &cache_mutex,
                     &cache]() {
      try {
        Coordinates coordinates;
        const std::string name = ParseName(*placemark);
        std::vector<Coordinates> linestrings;
        ParseMultiGeometry(*placemark, linestrings, coordinates, name);
        StitchLinestrings(linestrings, coordinates);
        BackfillElevation(coordinates, /* cache */LookupCache());
        WriteFile(name, coordinates, output_dir);

        cache_mutex.lock();
        cache.insert(cache.end(), coordinates.begin(), coordinates.end());
        cache_mutex.unlock();

        std::osyncstream(boost::nowide::cout)
            << "  Wrote " << coordinates.size() << " coordinates for " << name
            << std::endl;
        ++num_processed_successfully;
        --num_in_progress;
        busy.notify_one();
      } catch (const std::exception& error) {
        std::osyncstream(boost::nowide::cerr)
            << "error: " << error.what() << std::endl;
        ++num_failed;
        --num_in_progress;
        busy.notify_one();
      }
    });
  }
  io_service.stop();
  threads.join_all();

  WriteCache(std::move(cache), output_dir);
}

void Main(std::string_view input_dir,
          std::optional<std::string_view> output_dir_string) {
  if (!output_dir_string.has_value()) {
    output_dir_string = input_dir;
  }
  const boost::filesystem::path output_dir(output_dir_string->data());
  if (!boost::filesystem::is_directory(output_dir)) {
    throw std::invalid_argument(boost::str(boost::format("Not a directory: \"%s\"") %
                                *output_dir_string));
  }

  for (boost::filesystem::directory_entry& entry :
       boost::filesystem::directory_iterator(input_dir.data())) {
    if (!boost::filesystem::is_regular_file(entry)) {
      continue;
    }
    if (boost::algorithm::to_lower_copy(entry.path().extension().string()) !=
        ".kml") {
      continue;
    }
    std::osyncstream(boost::nowide::cout) << "Reading: " << entry << std::endl;
    try {
      ConvertFile(entry.path().string(), output_dir);
    } catch (const std::exception& error) {
      std::osyncstream(boost::nowide::cerr)
          << "error: " << error.what() << std::endl;
    }
  }
  boost::nowide::cout << "Succeeded!" << std::endl;
}

}  // namespace

int main(int argc, char** argv) {
  boost::nowide::nowide_filesystem();
  boost::nowide::args _(argc, argv);  // Fix arguments - make them UTF-8
  try {
    boost::program_options::options_description flags_description(
        "Supported options");
    flags_description.add_options()("help", "List command line options")(
        "input_dir", boost::program_options::value<std::string>(),
        "Input directory containing GPX files.")(
        "output_dir", boost::program_options::value<std::string>(),
        "Output directory for KML results. Defaults to input_dir.");
    boost::program_options::positional_options_description positional_options;
    positional_options.add("input_dir", 1);

    boost::program_options::variables_map flags;
    boost::program_options::store(
        boost::program_options::command_line_parser(argc, argv)
            .options(flags_description)
            .positional(positional_options)
            .run(),
        flags);
    boost::program_options::notify(flags);

    if (flags.count("help") || flags.empty()) {
      boost::nowide::cout << flags_description << std::endl;
      return EXIT_SUCCESS;
    }
    if (!flags.count("input_dir")) {
      boost::nowide::cout << "input_dir must be provided!\n";
      boost::nowide::cout << flags_description << std::endl;
      return EXIT_FAILURE;
    }
    std::optional<std::string> output_dir;
    if (flags.contains("output_dir")) {
      output_dir = flags["output_dir"].as<std::string>();
    }
    Main(flags["input_dir"].as<std::string>(), output_dir);
  } catch (const std::exception& error) {
    boost::nowide::cerr << "error: " << error.what() << std::endl;
    return EXIT_FAILURE;
  } catch (...) {
    boost::nowide::cerr << "Unknown error." << std::endl;
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
