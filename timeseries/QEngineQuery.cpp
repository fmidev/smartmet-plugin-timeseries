#include "QEngineQuery.h"
#include "AggregationInterval.h"
#include "Config.h"
#include "Engines.h"
#include "LocationTools.h"
#include "Plugin.h"
#include "PostProcessing.h"
#include "ProducerDataPeriod.h"
#include "Query.h"
#include "QueryLevelDataCache.h"
#include "State.h"
#include "UtilityFunctions.h"
#include <boost/algorithm/string.hpp>
#include <engines/geonames/Engine.h>
#include <engines/geonames/WktGeometry.h>
#include <engines/querydata/Engine.h>
#include <engines/querydata/ParameterOptions.h>
#include <engines/querydata/ValidTimeList.h>
#include <macgyver/Cancellation.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/LocalDateTime.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TimeZones.h>
#include <newbase/NFmiFastQueryInfo.h>
#include <newbase/NFmiIndexMask.h>
#include <newbase/NFmiIndexMaskTools.h>
#include <newbase/NFmiLocation.h>
#include <newbase/NFmiString.h>
#include <newbase/NFmiSvgPath.h>
#include <newbase/NFmiSvgTools.h>
#include <spine/Parameter.h>
#include <timeseries/OptionParsers.h>
#include <timeseries/ParameterFactory.h>
#include <timeseries/ParameterKeywords.h>
#include <timeseries/ParameterTools.h>
#include <timeseries/RequestLimits.h>
#include <timeseries/TimeSeriesGeneratorCache.h>
#include <timeseries/TimeSeriesGeneratorOptions.h>
#include <timeseries/TimeSeriesInclude.h>
#include <timeseries/TimeSeriesTypes.h>
#include <cstddef>
#include <list>
#include <memory>
#include <ogr_geometry.h>
#include <set>
#include <utility>

namespace SmartMet::Engine::Gis
{
class GeometryStorage;
}  // namespace SmartMet::Engine::Gis

namespace SmartMet
{
namespace Plugin
{
namespace TimeSeries
{
namespace
{

void require_producer(const std::string& producer, const std::string& place)
{
  try
  {
    if (producer.empty())
    {
      Fmi::Exception ex(BCP, "No data available for " + place);
      ex.disableLogging();
      throw ex;
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void require_validtimes(const std::shared_ptr<Engine::Querydata::ValidTimeList>& validtimes,
                        const std::string& producer)
{
  try
  {
    if (!validtimes || validtimes->empty())
      throw Fmi::Exception(BCP, "Producer " + producer + " has no valid time steps");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool is_wkt_area(const Spine::LocationPtr& loc)
{
  try
  {
    if (loc->type == Spine::Location::Wkt)
    {
      auto geom = get_ogr_geometry(loc->name, loc->radius);

      if (!geom)
        return false;

      auto type = geom->getGeometryType();

      return (type == wkbPolygon || type == wkbMultiPolygon);
    }

    return false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool is_point_query(const Spine::LocationPtr& loc)
{
  try
  {
    if ((loc->type == Spine::Location::Place || loc->type == Spine::Location::CoordinatePoint) &&
        loc->radius == 0)
      return true;

    if (loc->type == Spine::Location::Wkt)
    {
      auto geom = get_ogr_geometry(loc->name, loc->radius);
      return (geom && geom->getGeometryType() == wkbPoint);
    }
    return false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::LocationList get_indexmask_locations(const NFmiIndexMask& indexmask,
                                            const Spine::LocationPtr& loc,
                                            const Engine::Querydata::Q& qi,
                                            const Engine::Geonames::Engine& geoengine)
{
  try
  {
    Spine::LocationList loclist;

    for (const auto& mask : indexmask)
    {
      NFmiPoint coord = qi->latLon(mask);
      Spine::Location location(*loc);
      location.longitude = coord.X();
      location.latitude = coord.Y();
      location.dem = geoengine.demHeight(location.longitude, location.latitude);
      location.covertype = geoengine.coverType(location.longitude, location.latitude);
      location.type = Spine::Location::CoordinatePoint;
      Spine::LocationPtr locPtr = std::make_shared<Spine::Location>(location);
      loclist.emplace_back(locPtr);
    }

    return loclist;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::TaggedLocationList get_locations_for_area(const NFmiIndexMask& indexmask,
                                                 const Spine::TaggedLocation& tloc,
                                                 const Spine::LocationPtr& area_loc,
                                                 const Engine::Querydata::Q& qi,
                                                 const Engine::Geonames::Engine& geoengine)
{
  try
  {
    Spine::TaggedLocationList tloclist;

    for (const auto& mask : indexmask)
    {
      NFmiPoint coord = qi->latLon(mask);
      Spine::Location location(*area_loc);
      location.longitude = coord.X();
      location.latitude = coord.Y();
      location.dem = geoengine.demHeight(location.longitude, location.latitude);
      location.covertype = geoengine.coverType(location.longitude, location.latitude);
      location.type = Spine::Location::CoordinatePoint;
      location.radius = 0;
      Spine::LocationPtr locPtr = std::make_shared<Spine::Location>(location);
      Spine::TaggedLocation new_tloc(tloc.tag, locPtr);
      tloclist.emplace_back(new_tloc);
    }

    return tloclist;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

NFmiIndexMask get_bbox_indexmask(const Spine::LocationPtr& loc, const Engine::Querydata::Q& qi)
{
  try
  {
    NFmiIndexMask indexmask;

    std::vector<std::string> coordinates;
    std::string place = get_name_base(loc->name);
    boost::algorithm::split(coordinates, place, boost::algorithm::is_any_of(","));
    if (coordinates.size() != 4)
      throw Fmi::Exception(
          BCP,
          "Invalid bbox parameter " + place + ", should be in format 'lon,lat,lon,lat[:radius]'!");

    std::string lonstr1 = coordinates[0];
    std::string latstr1 = coordinates[1];
    std::string lonstr2 = coordinates[2];
    std::string latstr2 = coordinates[3];

    if (latstr2.find(':') != std::string::npos)
      latstr2.erase(latstr2.begin() + latstr2.find(':'), latstr2.end());

    double lon1 = Fmi::stod(lonstr1);
    double lat1 = Fmi::stod(latstr1);
    double lon2 = Fmi::stod(lonstr2);
    double lat2 = Fmi::stod(latstr2);

    NFmiSvgPath boundingBoxPath;
    NFmiSvgTools::BBoxToSvgPath(boundingBoxPath, lon1, lat1, lon2, lat2);
    indexmask = NFmiIndexMaskTools::MaskExpand(qi->grid(), boundingBoxPath, loc->radius);

    return indexmask;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

NFmiIndexMask get_area_indexmask(const Spine::TaggedLocation& tloc,
                                 const Spine::LocationPtr& loc,
                                 const Engine::Querydata::Q& qi,
                                 const Engine::Gis::GeometryStorage& geometryStorage,
                                 NFmiSvgPath& svgPath)
{
  try
  {
    NFmiIndexMask indexmask;

    if (loc->type != Spine::Location::Wkt)  // SVG for WKT has been extracted earlier
      get_svg_path(tloc, geometryStorage, svgPath);
    indexmask = NFmiIndexMaskTools::MaskExpand(qi->grid(), svgPath, loc->radius);

    return indexmask;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::TaggedLocationList get_tloclist(const Query& query,
                                       const Spine::TaggedLocation& tloc,
                                       const Spine::LocationPtr& loc,
                                       const Spine::LocationPtr& area_loc,
                                       const Engine::Querydata::Q& qi,
                                       const Engine::Geonames::Engine& geoengine,
                                       const Engine::Gis::GeometryStorage& geometryStorage,
                                       bool bbox_area,
                                       NFmiSvgPath& svgPath,
                                       const TS::RequestLimits& limits,
                                       std::size_t nlocations)
{
  try
  {
    if (loc->type == Spine::Location::Wkt)
      svgPath = query.wktGeometries.getSvgPath(tloc.loc->name);

    NFmiIndexMask indexmask;

    if (bbox_area)
      indexmask = get_bbox_indexmask(loc, qi);
    else
      indexmask = get_area_indexmask(tloc, loc, qi, geometryStorage, svgPath);

    // Check the limit before the grid points are converted into locations
    check_request_limit(limits, nlocations + indexmask.size(), TS::RequestLimitMember::LOCATIONS);

    return get_locations_for_area(indexmask, tloc, area_loc, qi, geoengine);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace

QEngineQuery::QEngineQuery(const Plugin& thePlugin) : itsPlugin(thePlugin) {}

// If query.groupareas is false, find out locations inside area and process them individaually
void QEngineQuery::resolveAreaLocations(Query& query,
                                        const State& state,
                                        const AreaProducers& areaproducers) const
{
  if (query.groupareas)
    return;

  Spine::TaggedLocationList tloclist;
  for (const auto& tloc : query.loptions->locations())
  {
    Spine::LocationPtr loc = tloc.loc;
    Spine::LocationPtr area_loc;
    NFmiSvgPath svgPath;

    if (tloc.loc->type == Spine::Location::BoundingBox)
      area_loc = get_bbox_location(
          get_name_base(tloc.loc->name), query.language, *itsPlugin.itsEngines.geoEngine);
    else
      area_loc = get_location_for_area(tloc,
                                       itsPlugin.itsGeometryStorage,
                                       query.language,
                                       *itsPlugin.itsEngines.geoEngine,
                                       &svgPath);

    auto producer = selectProducer(*area_loc, query, areaproducers);

    // An area without data is left as it is, the other areas are still expanded
    if (producer.empty())
    {
      tloclist.emplace_back(tloc);
      continue;
    }

    auto qi = (query.origintime ? state.get(producer, *query.origintime) : state.get(producer));

    bool bbox_area = (qi->isGrid() && loc->type == Spine::Location::BoundingBox);
    bool area_area =
        (qi->isGrid() &&
         (loc->type == Spine::Location::Area || is_wkt_area(loc) ||
          ((loc->type == Spine::Location::Place || loc->type == Spine::Location::CoordinatePoint) &&
           loc->radius > 0)));

    if (bbox_area || area_area)
    {
      auto tlocs = get_tloclist(query,
                                tloc,
                                loc,
                                area_loc,
                                qi,
                                *itsPlugin.itsEngines.geoEngine,
                                itsPlugin.itsGeometryStorage,
                                bbox_area,
                                svgPath,
                                itsPlugin.itsConfig.requestLimits(),
                                tloclist.size());

      tloclist.insert(tloclist.end(), tlocs.begin(), tlocs.end());
    }
    else
    {
      tloclist.emplace_back(tloc);
    }

    // Check while expanding so that a huge area is rejected before the next one is expanded
    check_request_limit(
        itsPlugin.itsConfig.requestLimits(), tloclist.size(), TS::RequestLimitMember::LOCATIONS);
  }

  query.loptions->setLocations(tloclist);
}

namespace
{
// Limit the query end time to the end of the producer data period. The end time is in
// UTC or in local time depending on the request, compare it in the same time
void limit_end_time_to_data_period(Query& q, const Fmi::LocalDateTime& data_period_endtime)
{
  if (data_period_endtime.is_not_a_date_time())
    return;

  const auto data_endtime = (q.toptions.endTimeUTC ? data_period_endtime.utc_time()
                                                   : data_period_endtime.local_time());
  if (q.toptions.endTime > data_endtime)
    q.toptions.endTime = data_endtime;
}
}  // namespace

// Test whether some producer has data for the location. The producer is selected as in
// fetchQEngineValues.
bool QEngineQuery::locationHasProducer(const Spine::TaggedLocation& tloc,
                                       const Query& query,
                                       const AreaProducers& areaproducers) const
{
  NFmiSvgPath svgPath;
  bool isWkt = false;
  auto resolved_loc = resolveLocation(tloc, query, svgPath, isWkt);
  return !selectProducer(*resolved_loc, query, areaproducers).empty();
}

std::vector<std::string> QEngineQuery::processQEngineQuery(
    const State& state,
    Query& masterquery,
    TS::OutputData& outputData,
    const AreaProducers& areaproducers,
    const ProducerDataPeriod& producerDataPeriod) const
{
  try
  {
    // If user wants to get grid points of area to separate lines, resolve coordinates inside area
    if (!masterquery.groupareas)
      resolveAreaLocations(masterquery, state, areaproducers);

    check_request_limit(itsPlugin.itsConfig.requestLimits(),
                        masterquery.poptions.parameterFunctions().size(),
                        TS::RequestLimitMember::PARAMETERS);

    // first timestep is here in utc
    Fmi::DateTime first_timestep = masterquery.latestTimestep;

    bool firstProducer = outputData.empty();

    std::vector<std::string> no_data_locations;
    std::set<std::string> processed_locations;
    for (const auto& tloc : masterquery.loptions->locations())
    {
      std::string location_id = get_location_id(tloc.loc);
      // Data for each location is fetched only once
      if (processed_locations.find(location_id) != processed_locations.end())
        continue;
      processed_locations.insert(location_id);

      // A location for which no producer has data is left out of the output instead of
      // failing the whole request. The request fails only if no location gets any data
      // (BRAINSTORM-3500). The producer is selected as in fetchQEngineValues.
      if (!locationHasProducer(tloc, masterquery, areaproducers))
      {
        no_data_locations.push_back(get_name_base(tloc.loc->name));
        continue;
      }

      Query q = masterquery;
      QueryLevelDataCache queryLevelDataCache;

      std::vector<TS::TimeSeriesData> tsdatavector;
      outputData.emplace_back(make_pair(location_id, tsdatavector));

      if (masterquery.timezone == LOCALTIME_PARAM)
        q.timezone = tloc.loc->timezone;

      q.toptions.startTime = first_timestep;
      if (!firstProducer)
        q.toptions.startTime += Fmi::Minutes(1);

      // producer can be alias, get actual producer
      std::string producer(selectProducer(*(tloc.loc), q, areaproducers));
      bool isClimatologyProducer =
          (producer.empty()
               ? false
               : itsPlugin.itsEngines.qEngine->getProducerConfig(producer).isclimatology);

      Fmi::LocalDateTime data_period_endtime(producerDataPeriod.getLocalEndTime(
          producer, q.timezone, itsPlugin.itsEngines.geoEngine->getTimeZones()));

      // Reset for each new location, since fetchQEngineValues modifies it
      auto old_start_time = q.toptions.startTime;

      int column = 0;
      for (const TS::ParameterAndFunctions& paramfunc : q.poptions.parameterFunctions())
      {
        Fmi::check_cancelled();

        // reset to original start time for each new location
        q.toptions.startTime = old_start_time;

        // every parameter starts from the same row
        if (!isClimatologyProducer)
          limit_end_time_to_data_period(q, data_period_endtime);
        fetchQEngineValues(state,
                           paramfunc,
                           q.precisions[column],
                           tloc,
                           q,
                           areaproducers,
                           producerDataPeriod,
                           queryLevelDataCache,
                           outputData);
        column++;
        check_request_limit(itsPlugin.itsConfig.requestLimits(),
                            TS::number_of_elements(outputData),
                            TS::RequestLimitMember::ELEMENTS);
      }
      // get the latest_timestep from previous query
      masterquery.latestTimestep = q.latestTimestep;
      masterquery.lastpoint = q.lastpoint;
    }
    return no_data_locations;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void QEngineQuery::fetchQEngineValues(const State& state,
                                      const Query& query,
                                      const std::string& producer,
                                      const TS::ParameterAndFunctions& paramfunc,
                                      const Spine::TaggedLocation& tloc,
                                      const ProducerDataPeriod& producerDataPeriod,
                                      const Engine::Querydata::Q& qi,
                                      double /*maxdist*/,
                                      int precision,
                                      bool isPointQuery,
                                      bool loadDataLevels,
                                      float levelValue,
                                      const std::string& levelType,
                                      const std::optional<float>& height,
                                      const std::optional<float>& pressure,
                                      QueryLevelDataCache& queryLevelDataCache,
                                      std::vector<TS::TimeSeriesData>& aggregatedData) const
{
  try
  {
    auto paramname = paramfunc.parameter.name();
    auto tz = itsPlugin.itsEngines.geoEngine->getTimeZones().time_zone_from_string(query.timezone);
    auto tlist = generateTList(query, producer, producerDataPeriod);

    if (tlist.empty())
      return;

    check_request_limit(
        itsPlugin.itsConfig.requestLimits(), tlist.size(), TS::RequestLimitMember::TIMESTEPS);

    auto querydata_tlist = generateQEngineQueryTimes(query, paramname);

    std::pair<float, std::string> cacheKey(loadDataLevels ? qi->levelValue() : levelValue,
                                           levelType + paramname);

    if (isPointQuery && !qi->isGrid() && query.numberofstations > 1)
    {
      // Pointwise (station) querydata with numberofstations>1: return the N nearest stations
      stationsQuery(query,
                    producer,
                    paramfunc,
                    tloc,
                    querydata_tlist,
                    tlist,
                    cacheKey,
                    state,
                    qi,
                    query.maxdistance_kilometers(),
                    precision,
                    loadDataLevels,
                    pressure,
                    height,
                    queryLevelDataCache,
                    aggregatedData);
    }
    else if (isPointQuery)
    {
      pointQuery(query,
                 producer,
                 paramfunc,
                 tloc,
                 querydata_tlist,
                 tlist,
                 cacheKey,
                 state,
                 qi,
                 query.maxdistance_kilometers(),
                 precision,
                 loadDataLevels,
                 pressure,
                 height,
                 queryLevelDataCache,
                 aggregatedData);
    }
    else
    {
      areaQuery(query,
                producer,
                paramfunc,
                tloc,
                querydata_tlist,
                tlist,
                cacheKey,
                state,
                qi,
                query.maxdistance_kilometers(),
                precision,
                loadDataLevels,
                pressure,
                height,
                queryLevelDataCache,
                aggregatedData);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void QEngineQuery::fetchQEngineValues(const State& state,
                                      const TS::ParameterAndFunctions& paramfunc,
                                      int precision,
                                      const Spine::TaggedLocation& tloc,
                                      Query& query,
                                      const AreaProducers& areaproducers,
                                      const ProducerDataPeriod& producerDataPeriod,
                                      QueryLevelDataCache& queryLevelDataCache,
                                      TS::OutputData& outputData) const
{
  try
  {
    Spine::LocationPtr loc = tloc.loc;
    std::string place = get_name_base(loc->name);

    NFmiSvgPath svgPath;
    bool isWkt = false;
    loc = resolveLocation(tloc, query, svgPath, isWkt);

    if (query.timezone == LOCALTIME_PARAM)
      query.timezone = loc->timezone;

    // Select the producer for the coordinate
    auto producer = selectProducer(*loc, query, areaproducers);

    require_producer(producer, place);

    auto qi = (query.origintime ? state.get(producer, *query.origintime) : state.get(producer));

    const auto validtimes = qi->validTimes();
    require_validtimes(validtimes, producer);

    query.toptions.setDataTimes(validtimes, qi->isClimatology());

    // No area operations allowed for non-grid data
    bool isPointQuery = is_point_query(loc);
    if (!qi->isGrid() && !isPointQuery)
      return;

    std::string country = state.getGeoEngine().countryName(loc->iso2, query.language);

    std::vector<TS::TimeSeriesData> aggregatedData;  // store here data of all levels

    // If no pressures/heights are chosen, loading all or just chosen data levels.
    //
    // Otherwise loading chosen data levels if any, then the chosen pressure
    // and/or height levels (interpolated values at chosen pressures/heights)

    bool loadDataLevels =
        (!query.levels.empty() || (query.pressures.empty() && query.heights.empty()));

    // Check the total number of levels
    std::set<float> received_levels;
    if (loadDataLevels)
    {
      for (qi->resetLevel(); qi->nextLevel();)
      {
        float levelValue = qi->levelValue();

        // check if only some levels are chosen
        int level = static_cast<int>(levelValue);
        if (!query.levels.empty() && query.levels.find(level) == query.levels.end())
          continue;

        received_levels.insert(levelValue);
      }
    }

    check_request_limit(itsPlugin.itsConfig.requestLimits(),
                        received_levels.size() + query.heights.size() + query.pressures.size(),
                        TS::RequestLimitMember::LEVELS);

    if (loadDataLevels)
    {
      for (qi->resetLevel(); qi->nextLevel();)
      {
        float levelValue = qi->levelValue();

        int level = static_cast<int>(levelValue);
        if (!query.levels.empty() && query.levels.find(level) == query.levels.end())
          continue;

        Fmi::check_cancelled();
        fetchQEngineValues(state,
                           query,
                           producer,
                           paramfunc,
                           tloc,
                           producerDataPeriod,
                           qi,
                           query.maxdistance_kilometers(),
                           precision,
                           isPointQuery,
                           loadDataLevels,
                           levelValue,
                           "data:",
                           {},
                           {},
                           queryLevelDataCache,
                           aggregatedData);
      }
    }

    for (auto pressure : query.pressures)
    {
      Fmi::check_cancelled();
      fetchQEngineValues(state,
                         query,
                         producer,
                         paramfunc,
                         tloc,
                         producerDataPeriod,
                         qi,
                         query.maxdistance_kilometers(),
                         precision,
                         isPointQuery,
                         false,  // loadDataLevels
                         pressure,
                         "pressure:",
                         {},
                         pressure,
                         queryLevelDataCache,
                         aggregatedData);
    }

    for (auto height : query.heights)
    {
      Fmi::check_cancelled();
      fetchQEngineValues(state,
                         query,
                         producer,
                         paramfunc,
                         tloc,
                         producerDataPeriod,
                         qi,
                         query.maxdistance_kilometers(),
                         precision,
                         isPointQuery,
                         false,  // loadDataLevels
                         height,
                         "height:",
                         height,
                         {},
                         queryLevelDataCache,
                         aggregatedData);
    }

    // store level-data
    PostProcessing::store_data(aggregatedData, query, outputData);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

TS::TimeSeriesGenerator::LocalTimeList QEngineQuery::generateQEngineQueryTimes(
    const Query& query, const std::string& paramname) const
{
  try
  {
    auto tz = itsPlugin.itsEngines.geoEngine->getTimeZones().time_zone_from_string(query.timezone);
    // Limit the full list, it is interpolated as is even if the output is trimmed to the data
    const auto maxtimes = itsPlugin.itsConfig.requestLimits().maxtimes;
    auto tlist = itsPlugin.itsTimeSeriesCache->generate(query.toptions, tz, maxtimes);

    // time list may be empty for example due to bad query string options
    if (tlist->empty())
      return *tlist;

    if (query.maxAggregationIntervals.find(paramname) == query.maxAggregationIntervals.end())
      return *tlist;

    unsigned int aggregationIntervalBehind = query.maxAggregationIntervals.at(paramname).behind;
    unsigned int aggregationIntervalAhead = query.maxAggregationIntervals.at(paramname).ahead;

    // If no aggregation happens just return tlist
    if (aggregationIntervalBehind == 0 && aggregationIntervalAhead == 0)
      return *tlist;

    // If we are going to do aggregation, we get all timesteps between starttime and endtime from
    // query data file. After aggregation only the requested timesteps are shown to user
    std::set<Fmi::LocalDateTime> qdtimesteps(tlist->begin(), tlist->end());

    // time frame is extended by aggregation interval
    Fmi::LocalDateTime timeseriesStartTime = *(tlist->begin());
    Fmi::LocalDateTime timeseriesEndTime = *(--tlist->end());
    timeseriesStartTime -= Fmi::Minutes(aggregationIntervalBehind);
    timeseriesEndTime += Fmi::Minutes(aggregationIntervalAhead);

    TS::TimeSeriesGeneratorOptions topt = query.toptions;

    topt.startTime = (query.toptions.startTimeUTC ? timeseriesStartTime.utc_time()
                                                  : timeseriesStartTime.local_time());
    topt.endTime =
        (query.toptions.endTimeUTC ? timeseriesEndTime.utc_time() : timeseriesEndTime.local_time());

    // generate timelist for aggregation. The period is extended by the aggregation interval,
    // hence a more generous limit than for the requested times.
    tlist = itsPlugin.itsTimeSeriesCache->generate(topt, tz, 2 * maxtimes);
    qdtimesteps.insert(tlist->begin(), tlist->end());

    // for aggregation generate timesteps also between fixed times
    if (topt.mode == TS::TimeSeriesGeneratorOptions::FixedTimes ||
        topt.mode == TS::TimeSeriesGeneratorOptions::TimeSteps)
    {
      topt.mode = TS::TimeSeriesGeneratorOptions::DataTimes;
      topt.timeSteps = std::nullopt;
      topt.timeStep = std::nullopt;
      topt.timeList.clear();

      // generate timelist for aggregation
      tlist = itsPlugin.itsTimeSeriesCache->generate(topt, tz);
      qdtimesteps.insert(tlist->begin(), tlist->end());
    }

    // add timesteps to LocalTimeList
    TS::TimeSeriesGenerator::LocalTimeList ret;
    for (const auto& ldt : qdtimesteps)
      ret.push_back(ldt);

#ifdef MYDEBUG
    std::cout << "Timesteps for timeseries: " << std::endl;
    for (const Fmi::LocalDateTime& ldt : ret)
    {
      std::cout << ldt << std::endl;
    }
#endif

    return ret;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void QEngineQuery::pointQuery(const Query& theQuery,
                              const std::string& theProducer,
                              const TS::ParameterAndFunctions& theParamFunc,
                              const Spine::TaggedLocation& theTLoc,
                              const TS::TimeSeriesGenerator::LocalTimeList& theQueryDataTlist,
                              const TS::TimeSeriesGenerator::LocalTimeList& theRequestedTList,
                              const std::pair<float, std::string>& theCacheKey,
                              const State& theState,
                              const Engine::Querydata::Q& theQ,
                              double theMaxDist,
                              int thePrecision,
                              bool theLoadDataLevels,
                              std::optional<float> thePressure,
                              std::optional<float> theHeight,
                              QueryLevelDataCache& theQueryLevelDataCache,
                              std::vector<TS::TimeSeriesData>& theAggregatedData) const
{
  try
  {
    TS::TimeSeriesPtr querydata_result;
    const auto& paramname = theParamFunc.parameter.name();

    auto loc = theTLoc.loc;
    NFmiSvgPath svgPath;
    bool isWkt = false;
    loc = resolveLocation(theTLoc, theQuery, svgPath, isWkt);
    const auto country = itsPlugin.itsEngines.geoEngine->countryName(loc->iso2, theQuery.language);

    // if we have fetched the data for this parameter earlier, use it
    if (theQueryLevelDataCache.itsTimeSeries.find(theCacheKey) !=
        theQueryLevelDataCache.itsTimeSeries.end())
    {
      querydata_result = theQueryLevelDataCache.itsTimeSeries[theCacheKey];
    }
    else if ((paramname == "fmisid" && loc->fmisid) || paramname == "wsi")
    {
      // WmoStationNumber, Wmo, RWSID may be obtained from point querydata, hence Q.cpp handles
      // them. If the location has no fmisid, we try using point querydata station number instead

      querydata_result = std::make_shared<TS::TimeSeries>();
      for (const auto& t : theQueryDataTlist)
      {
        if (loc->fmisid && paramname == "fmisid")
          querydata_result->emplace_back(TS::TimedValue(t, *(loc->fmisid)));
        else
          querydata_result->emplace_back(TS::TimedValue(t, TS::None()));
      }
    }
    else if (UtilityFunctions::is_special_parameter(paramname) && paramname != "fmisid")
    {
      // we want to get fmisid from point querydata instead
      querydata_result = std::make_shared<TS::TimeSeries>();
      UtilityFunctions::get_special_parameter_values(paramname,
                                                     thePrecision,
                                                     theQueryDataTlist,
                                                     loc,
                                                     theQuery,
                                                     theState,
                                                     itsPlugin.itsEngines.geoEngine->getTimeZones(),
                                                     querydata_result);
    }
    else
    {
      Spine::Parameter param = TS::get_query_param(theParamFunc.parameter);

      Engine::Querydata::ParameterOptions querydata_param(param,
                                                          theProducer,
                                                          *loc,
                                                          country,
                                                          theTLoc.tag,
                                                          *theQuery.timeformatter,
                                                          theQuery.timestring,
                                                          theQuery.language,
                                                          theQuery.outlocale,
                                                          theQuery.timezone,
                                                          theQuery.findnearestvalidpoint,
                                                          theMaxDist,
                                                          theQuery.lastpoint);

      // one location, list of local times (no radius -> pointforecast)
      if (theLoadDataLevels)
        querydata_result = theQ->values(querydata_param, theQueryDataTlist);
      else if (thePressure)
        querydata_result =
            theQ->valuesAtPressure(querydata_param, theQueryDataTlist, *thePressure);
      else
        querydata_result = theQ->valuesAtHeight(querydata_param, theQueryDataTlist, *theHeight);
    }
    if (!querydata_result->empty())
    {
      if (theParamFunc.parameter.name() == "x" || theParamFunc.parameter.name() == "y")
        TS::transform_wgs84_coordinates(
            theParamFunc.parameter.name(), theQuery.crs, *loc, *querydata_result);

      theQueryLevelDataCache.itsTimeSeries.insert(make_pair(theCacheKey, querydata_result));
    }

    auto aggregated_querydata_result =
        TS::aggregate(querydata_result, theParamFunc.functions, theRequestedTList);
    aggregated_querydata_result =
        TS::erase_redundant_timesteps(aggregated_querydata_result, theRequestedTList);
    theAggregatedData.emplace_back(aggregated_querydata_result);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::LocationList QEngineQuery::getLocationListForPath(const Query& theQuery,
                                                         const Spine::TaggedLocation& theTLoc,
                                                         const std::string& place,
                                                         const NFmiSvgPath& svgPath,
                                                         const State& theState,
                                                         bool isWkt) const
{
  try
  {
    Spine::LocationList llist;

    if (isWkt)
    {
      OGRwkbGeometryType geomType = theQuery.wktGeometries.getGeometry(place)->getGeometryType();
      if (geomType == wkbMultiLineString)
      {
        // OGRMultiLineString -> handle each LineString separately
        std::list<NFmiSvgPath> svgList = theQuery.wktGeometries.getSvgPaths(place);
        for (const auto& svg : svgList)
        {
          Spine::LocationList ll = get_location_list(svg,
                                                     theTLoc.tag,
                                                     theQuery.step,
                                                     theState.getGeoEngine(),
                                                     itsPlugin.itsConfig.requestLimits());
          if (!ll.empty())
            llist.insert(llist.end(), ll.begin(), ll.end());
        }
      }
      else if (geomType == wkbMultiPoint)
      {
        llist = theQuery.wktGeometries.getLocations(place);
      }
      else if (geomType == wkbLineString)
      {
        // For LineString svgPath has been extracted earlier
        llist = get_location_list(svgPath,
                                  theTLoc.tag,
                                  theQuery.step,
                                  theState.getGeoEngine(),
                                  itsPlugin.itsConfig.requestLimits());
      }
    }
    else
    {
      llist = get_location_list(svgPath,
                                theTLoc.tag,
                                theQuery.step,
                                theState.getGeoEngine(),
                                itsPlugin.itsConfig.requestLimits());
    }

    return llist;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

TS::TimeSeriesGroupPtr QEngineQuery::getQEngineValuesForArea(
    const Query& theQuery,
    const std::string& theProducer,
    const TS::ParameterAndFunctions& theParamFunc,
    const Spine::TaggedLocation& theTLoc,
    const Spine::LocationPtr& loc,
    const TS::TimeSeriesGenerator::LocalTimeList& theQueryDataTlist,
    const State& theState,
    const Engine::Querydata::Q& theQ,
    double theMaxDist,
    int thePrecision,
    bool theLoadDataLevels,
    std::optional<float> thePressure,
    std::optional<float> theHeight,
    const std::string& paramname,
    const Spine::LocationList& llist,
    const std::optional<NFmiPoint>& theDistanceReferencePoint) const
{
  try
  {
    TS::TimeSeriesGroupPtr querydata_result;

    if (UtilityFunctions::is_special_parameter(paramname))
    {
      querydata_result = std::make_shared<TS::TimeSeriesGroup>();
      UtilityFunctions::get_special_parameter_values(paramname,
                                                     thePrecision,
                                                     theQueryDataTlist,
                                                     llist,
                                                     theQuery,
                                                     theState,
                                                     itsPlugin.itsEngines.geoEngine->getTimeZones(),
                                                     querydata_result);
    }
    else
    {
      Spine::Parameter param = TS::get_query_param(theParamFunc.parameter);
      const auto country =
          itsPlugin.itsEngines.geoEngine->countryName(loc->iso2, theQuery.language);

      Engine::Querydata::ParameterOptions querydata_param(param,
                                                          theProducer,
                                                          *loc,
                                                          country,
                                                          theTLoc.tag,
                                                          *theQuery.timeformatter,
                                                          theQuery.timestring,
                                                          theQuery.language,
                                                          theQuery.outlocale,
                                                          theQuery.timezone,
                                                          theQuery.findnearestvalidpoint,
                                                          theMaxDist,
                                                          theQuery.lastpoint);

      // When the point query has been expanded into several nearby stations, distance/direction
      // must be measured from the original query point rather than from each station's own location
      querydata_param.distanceReferencePoint = theDistanceReferencePoint;

      // list of locations, list of local times
      if (theLoadDataLevels)
        querydata_result = theQ->values(
            querydata_param, llist, theQueryDataTlist, theQuery.maxdistance_kilometers());
      else if (thePressure)
        querydata_result = theQ->valuesAtPressure(querydata_param,
                                                  llist,
                                                  theQueryDataTlist,
                                                  theQuery.maxdistance_kilometers(),
                                                  *thePressure);
      else
        querydata_result = theQ->valuesAtHeight(querydata_param,
                                                llist,
                                                theQueryDataTlist,
                                                theQuery.maxdistance_kilometers(),
                                                *theHeight);
    }

    return querydata_result;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::LocationList QEngineQuery::getLocationListForArea(const Spine::TaggedLocation& theTLoc,
                                                         const Spine::LocationPtr& loc,
                                                         const Engine::Querydata::Q& theQ,
                                                         NFmiSvgPath& svgPath,
                                                         bool isWkt) const
{
  try
  {
    NFmiIndexMask mask;

    if (loc->type == Spine::Location::BoundingBox)
    {
      const auto place = get_name_base(loc->name);
      std::vector<std::string> coordinates;
      boost::algorithm::split(coordinates, place, boost::algorithm::is_any_of(","));
      if (coordinates.size() != 4)
        throw Fmi::Exception(BCP,
                             "Invalid bbox parameter " + place +
                                 ", should be in format 'lon,lat,lon,lat[:radius]'!");

      std::string lonstr1 = coordinates[0];
      std::string latstr1 = coordinates[1];
      std::string lonstr2 = coordinates[2];
      std::string latstr2 = coordinates[3];

      if (latstr2.find(':') != std::string::npos)
        latstr2.erase(latstr2.begin() + latstr2.find(':'), latstr2.end());

      double lon1 = Fmi::stod(lonstr1);
      double lat1 = Fmi::stod(latstr1);
      double lon2 = Fmi::stod(lonstr2);
      double lat2 = Fmi::stod(latstr2);

      NFmiSvgPath boundingBoxPath;
      NFmiSvgTools::BBoxToSvgPath(boundingBoxPath, lon1, lat1, lon2, lat2);
      mask = NFmiIndexMaskTools::MaskExpand(theQ->grid(), boundingBoxPath, loc->radius);
    }
    else if (loc->type == Spine::Location::Area || loc->type == Spine::Location::Place ||
             loc->type == Spine::Location::CoordinatePoint)
    {
      if (!isWkt)  // SVG for WKT has been extracted earlier
        get_svg_path(theTLoc, itsPlugin.itsGeometryStorage, svgPath);
      // If SVG has been extracted earlier the radius is already included
      mask = NFmiIndexMaskTools::MaskExpand(theQ->grid(), svgPath, isWkt ? 0 : loc->radius);
    }
    // Indexmask (indexed locations on the area)
    return get_indexmask_locations(mask, loc, theQ, *itsPlugin.itsEngines.geoEngine);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void QEngineQuery::areaQuery(const Query& theQuery,
                             const std::string& theProducer,
                             const TS::ParameterAndFunctions& theParamFunc,
                             const Spine::TaggedLocation& theTLoc,
                             const TS::TimeSeriesGenerator::LocalTimeList& theQueryDataTlist,
                             const TS::TimeSeriesGenerator::LocalTimeList& theRequestedTList,
                             const std::pair<float, std::string>& theCacheKey,
                             const State& theState,
                             const Engine::Querydata::Q& theQ,
                             double theMaxDist,
                             int thePrecision,
                             bool theLoadDataLevels,
                             std::optional<float> thePressure,
                             std::optional<float> theHeight,
                             QueryLevelDataCache& theQueryLevelDataCache,
                             std::vector<TS::TimeSeriesData>& theAggregatedData) const
{
  try
  {
    auto loc = theTLoc.loc;

    auto place = get_name_base(loc->name);
    const auto& paramname = theParamFunc.parameter.name();

    bool isWkt = false;
    NFmiSvgPath svgPath;
    loc = resolveLocation(theTLoc, theQuery, svgPath, isWkt);
    const auto country = itsPlugin.itsEngines.geoEngine->countryName(loc->iso2, theQuery.language);

    TS::TimeSeriesGroupPtr querydata_result;

    if (theQueryLevelDataCache.itsTimeSeriesGroups.find(theCacheKey) !=
        theQueryLevelDataCache.itsTimeSeriesGroups.end())
    {
      querydata_result = theQueryLevelDataCache.itsTimeSeriesGroups[theCacheKey];
    }
    else
    {
      if (loc->type == Spine::Location::Path)
      {
        Spine::LocationList llist =
            getLocationListForPath(theQuery, theTLoc, place, svgPath, theState, isWkt);

        check_request_limit(
            itsPlugin.itsConfig.requestLimits(), llist.size(), TS::RequestLimitMember::LOCATIONS);

        querydata_result = getQEngineValuesForArea(theQuery,
                                                   theProducer,
                                                   theParamFunc,
                                                   theTLoc,
                                                   loc,
                                                   theQueryDataTlist,
                                                   theState,
                                                   theQ,
                                                   theMaxDist,
                                                   thePrecision,
                                                   theLoadDataLevels,
                                                   thePressure,
                                                   theHeight,
                                                   paramname,
                                                   llist);
      }
      else if (theQ->isGrid() &&
               (loc->type == Spine::Location::BoundingBox || loc->type == Spine::Location::Area ||
                loc->type == Spine::Location::Place ||
                loc->type == Spine::Location::CoordinatePoint))
      {
        Spine::LocationList llist = getLocationListForArea(theTLoc, loc, theQ, svgPath, isWkt);
        check_request_limit(
            itsPlugin.itsConfig.requestLimits(), llist.size(), TS::RequestLimitMember::LOCATIONS);

        querydata_result = getQEngineValuesForArea(theQuery,
                                                   theProducer,
                                                   theParamFunc,
                                                   theTLoc,
                                                   loc,
                                                   theQueryDataTlist,
                                                   theState,
                                                   theQ,
                                                   theMaxDist,
                                                   thePrecision,
                                                   theLoadDataLevels,
                                                   thePressure,
                                                   theHeight,
                                                   paramname,
                                                   llist);
      }

      // Only a WKT geometry which is not a point, a line or an area gets this far
      if (!querydata_result)
        throw Fmi::Exception(BCP, "Unsupported WKT geometry: " + place).disableStackTrace();

      if (!querydata_result->empty())
      {
        // if the value is not dependent on location inside area
        // we just need to have the first one
        if (!TS::parameter_is_arithmetic(theParamFunc.parameter))
        {
          auto dataIndependentValue = querydata_result->at(0);
          querydata_result->clear();
          querydata_result->push_back(dataIndependentValue);
        }

        if (theParamFunc.parameter.name() == "x" || theParamFunc.parameter.name() == "y")
          TS::transform_wgs84_coordinates(
              theParamFunc.parameter.name(), theQuery.crs, *querydata_result);

        theQueryLevelDataCache.itsTimeSeriesGroups.insert(make_pair(theCacheKey, querydata_result));
      }  // area handling
    }

    auto aggregated_query_data_result =
        TS::aggregate(querydata_result, theParamFunc.functions, theRequestedTList);

    if (!querydata_result->empty())
    {
      aggregated_query_data_result =
          TS::erase_redundant_timesteps(aggregated_query_data_result, theRequestedTList);
      theAggregatedData.emplace_back(aggregated_query_data_result);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::LocationList QEngineQuery::getNearestStationLocations(const Engine::Querydata::Q& theQ,
                                                             const Spine::LocationPtr& loc,
                                                             int numberofstations,
                                                             double theMaxDist) const
{
  try
  {
    Spine::LocationList llist;

    auto qinfo = theQ->info();

    // theMaxDist is in kilometers, NearestLocations expects meters
    NFmiLocation searchpoint(loc->longitude, loc->latitude);
    auto nearest = qinfo->NearestLocations(searchpoint, numberofstations, theMaxDist * 1000.0);

    for (const auto& index_distance : nearest)
    {
      const int index = index_distance.first;
      if (!qinfo->LocationIndex(index))
        continue;

      const NFmiPoint stationlatlon = qinfo->LatLon();

      // Copy the requested location and override coordinates and name with the station's own
      // values, so that the location dependent parameters (name, longitude, latitude, ...) refer to
      // the station. The 'distance' and 'direction' parameters are handled separately using the
      // original query point as the reference (see getQEngineValuesForArea).
      Spine::Location station(*loc);
      station.longitude = stationlatlon.X();
      station.latitude = stationlatlon.Y();
      station.name = qinfo->Location()->GetName().CharPtr();
      station.type = Spine::Location::CoordinatePoint;
      station.radius = 0;

      llist.emplace_back(std::make_shared<Spine::Location>(station));
    }

    return llist;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void QEngineQuery::stationsQuery(const Query& theQuery,
                                 const std::string& theProducer,
                                 const TS::ParameterAndFunctions& theParamFunc,
                                 const Spine::TaggedLocation& theTLoc,
                                 const TS::TimeSeriesGenerator::LocalTimeList& theQueryDataTlist,
                                 const TS::TimeSeriesGenerator::LocalTimeList& theRequestedTList,
                                 const std::pair<float, std::string>& theCacheKey,
                                 const State& theState,
                                 const Engine::Querydata::Q& theQ,
                                 double theMaxDist,
                                 int thePrecision,
                                 bool theLoadDataLevels,
                                 std::optional<float> thePressure,
                                 std::optional<float> theHeight,
                                 QueryLevelDataCache& theQueryLevelDataCache,
                                 std::vector<TS::TimeSeriesData>& theAggregatedData) const
{
  try
  {
    const auto& paramname = theParamFunc.parameter.name();

    NFmiSvgPath svgPath;
    bool isWkt = false;
    Spine::LocationPtr loc = resolveLocation(theTLoc, theQuery, svgPath, isWkt);

    TS::TimeSeriesGroupPtr querydata_result;

    if (theQueryLevelDataCache.itsTimeSeriesGroups.find(theCacheKey) !=
        theQueryLevelDataCache.itsTimeSeriesGroups.end())
    {
      querydata_result = theQueryLevelDataCache.itsTimeSeriesGroups[theCacheKey];
    }
    else
    {
      Spine::LocationList llist =
          getNearestStationLocations(theQ, loc, theQuery.numberofstations, theMaxDist);

      if (llist.empty())
        return;

      check_request_limit(
          itsPlugin.itsConfig.requestLimits(), llist.size(), TS::RequestLimitMember::LOCATIONS);

      // Distance and direction are measured from the original query point, not from each station
      std::optional<NFmiPoint> referencePoint(NFmiPoint(loc->longitude, loc->latitude));

      querydata_result = getQEngineValuesForArea(theQuery,
                                                 theProducer,
                                                 theParamFunc,
                                                 theTLoc,
                                                 loc,
                                                 theQueryDataTlist,
                                                 theState,
                                                 theQ,
                                                 theMaxDist,
                                                 thePrecision,
                                                 theLoadDataLevels,
                                                 thePressure,
                                                 theHeight,
                                                 paramname,
                                                 llist,
                                                 referencePoint);

      if (!querydata_result->empty())
      {
        if (theParamFunc.parameter.name() == "x" || theParamFunc.parameter.name() == "y")
          TS::transform_wgs84_coordinates(
              theParamFunc.parameter.name(), theQuery.crs, *querydata_result);

        theQueryLevelDataCache.itsTimeSeriesGroups.insert(make_pair(theCacheKey, querydata_result));
      }
    }

    auto aggregated_query_data_result =
        TS::aggregate(querydata_result, theParamFunc.functions, theRequestedTList);

    if (!querydata_result->empty())
    {
      aggregated_query_data_result =
          TS::erase_redundant_timesteps(aggregated_query_data_result, theRequestedTList);
      theAggregatedData.emplace_back(aggregated_query_data_result);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Engine::Querydata::Producer QEngineQuery::selectProducer(const Spine::Location& location,
                                                         const Query& query,
                                                         const AreaProducers& areaproducers) const
{
  try
  {
    // Allow querydata to use data specific max distances if the maxdistance option
    // was not given in the query string

    bool use_data_max_distance = !query.maxdistanceOptionGiven;

    if (areaproducers.empty())
    {
      return itsPlugin.itsEngines.qEngine->find(location.longitude,
                                                location.latitude,
                                                query.maxdistance_kilometers(),
                                                use_data_max_distance,
                                                query.leveltype);
    }

    // Allow listed producers only
    return itsPlugin.itsEngines.qEngine->find(areaproducers,
                                              location.longitude,
                                              location.latitude,
                                              query.maxdistance_kilometers(),
                                              use_data_max_distance,
                                              query.leveltype);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Spine::LocationPtr QEngineQuery::resolveLocation(const Spine::TaggedLocation& tloc,
                                                 const Query& query,
                                                 NFmiSvgPath& svgPath,
                                                 bool& isWkt) const
{
  try
  {
    Spine::LocationPtr loc = tloc.loc;
    std::string place = get_name_base(loc->name);

    if (loc->type == Spine::Location::Wkt)
    {
      loc = query.wktGeometries.getLocation(tloc.loc->name);
      svgPath = query.wktGeometries.getSvgPath(tloc.loc->name);
      isWkt = true;
    }
    else if (loc->type == Spine::Location::Path || loc->type == Spine::Location::Area)
    {
      loc = get_location_for_area(tloc,
                                  itsPlugin.itsGeometryStorage,
                                  query.language,
                                  *itsPlugin.itsEngines.geoEngine,
                                  &svgPath);
    }
    else if (loc->type == Spine::Location::BoundingBox)
    {
      // get location info for center coordinate
      std::unique_ptr<Spine::Location> tmp =
          get_bbox_location(place, query.language, *itsPlugin.itsEngines.geoEngine);

      tmp->name = tloc.tag;
      tmp->type = tloc.loc->type;
      tmp->radius = tloc.loc->radius;
      loc.reset(tmp.release());
    }

    return loc;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

TS::TimeSeriesGenerator::LocalTimeList QEngineQuery::generateTList(
    const Query& query,
    const std::string& producer,
    const ProducerDataPeriod& producerDataPeriod) const
{
  try
  {
    auto tz = itsPlugin.itsEngines.geoEngine->getTimeZones().time_zone_from_string(query.timezone);
    // The limit applies before the list is trimmed to the end of the data
    auto tlist = *itsPlugin.itsTimeSeriesCache->generate(
        query.toptions, tz, itsPlugin.itsConfig.requestLimits().maxtimes);
    bool isClimatologyProducer =
        (producer.empty()
             ? false
             : itsPlugin.itsEngines.qEngine->getProducerConfig(producer).isclimatology);

    // remove timesteps that are later than last timestep in query data file
    // except from climatology
    if (!tlist.empty() && !isClimatologyProducer)
    {
      Fmi::LocalDateTime data_period_endtime = producerDataPeriod.getLocalEndTime(
          producer, query.timezone, itsPlugin.itsEngines.geoEngine->getTimeZones());

      while (!tlist.empty() && !data_period_endtime.is_not_a_date_time() &&
             *(--tlist.end()) > data_period_endtime)
      {
        tlist.pop_back();
      }
    }

    return tlist;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace TimeSeries
}  // namespace Plugin
}  // namespace SmartMet

// ======================================================================
