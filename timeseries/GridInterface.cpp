// ======================================================================
/*!
 * \brief SmartMet TimeSeries plugin implementation
 */
// ======================================================================
#include "GridInterface.h"
#include "AggregationInterval.h"
#include "LocationTools.h"
#include "PostProcessing.h"
#include "Query.h"
#include "State.h"
#include "UtilityFunctions.h"
#include <engines/geonames/WktGeometry.h>
#include <engines/grid/Engine.h>
#include <engines/grid/ParameterDetails.h>
#include <fmt/format.h>
#include <gis/CoordinateTransformation.h>
#include <gis/SpatialReference.h>
#include <grid-content/contentServer/definition/FileInfo.h>
#include <grid-content/contentServer/definition/GenerationInfo.h>
#include <grid-content/contentServer/definition/GenerationInfoList.h>
#include <grid-content/contentServer/definition/ProducerInfo.h>
#include <grid-content/contentServer/definition/ServiceInterface.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-content/queryServer/definition/Query.h>
#include <grid-content/queryServer/definition/QueryParameter.h>
#include <grid-files/common/AdditionalParameters.h>
#include <grid-files/common/Attribute.h>
#include <grid-files/common/AttributeList.h>
#include <grid-files/common/Coordinate.h>
#include <grid-files/common/GeneralFunctions.h>
#include <grid-files/common/ShowFunction.h>
#include <grid-files/grid/GridValue.h>
#include <grid-files/grid/GridValueList.h>
#include <grid-files/identification/GridDef.h>
#include <macgyver/Cancellation.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TimeFormatter.h>
#include <macgyver/TimeZones.h>
#include <macgyver/ValueFormatter.h>
#include <spine/Parameter.h>
#include <timeseries/DataFunction.h>
#include <timeseries/LocationParameters.h>
#include <timeseries/OptionParsers.h>
#include <timeseries/ParameterFactory.h>
#include <timeseries/ParameterKeywords.h>
#include <timeseries/ParameterTools.h>
#include <timeseries/RequestLimits.h>
#include <timeseries/TimeParameters.h>
#include <timeseries/TimeSeries.h>
#include <timeseries/TimeSeriesGenerator.h>
#include <timeseries/TimeSeriesTypes.h>
#include <timeseries/TimeSeriesUtility.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <iterator>
#include <list>
#include <map>
#include <ogr_geometry.h>
#include <optional>
#include <sstream>
#include <strings.h>
#include <utility>

namespace SmartMet::Plugin::TimeSeries
{
class ProducerDataPeriod;
}  // namespace SmartMet::Plugin::TimeSeries

#define FUNCTION_TRACE FUNCTION_TRACE_OFF

using namespace std;

namespace
{
  Fmi::DateTime y1900(Fmi::Date(1900, 1, 1));
  Fmi::DateTime y1970(Fmi::Date(1970, 1, 1));
  Fmi::DateTime y2100(Fmi::Date(2100, 1, 1));

  Fmi::TimeZonePtr utc("Etc/UTC");
} // anonymous namespace

namespace SmartMet
{
namespace Plugin
{
namespace TimeSeries
{

const uint TimeseriesFunctionFlag = 1U << 31;


namespace
{
// True if none of the parameters needs data values. Location and time parameters such as
// lat and lon are classified as data derived since for point data they come from the data,
// but for grids they are calculated from the query coordinates and times.
bool is_data_independent_query(const TS::OptionParsers::ParameterList& theParams)
{
  return std::all_of(theParams.begin(),
                     theParams.end(),
                     [](const Spine::Parameter& param)
                     {
                       return TS::is_data_independent(param) ||
                              UtilityFunctions::is_special_parameter(param.name());
                     });
}

void erase_redundant_timesteps(TS::TimeSeries& ts, std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  FUNCTION_TRACE
  try
  {
    TS::TimeSeries no_redundant;
    no_redundant.reserve(ts.size());
    std::set<Fmi::LocalDateTime> newTimes;

    for (const auto& tv : ts)
    {
      if (aggregationTimes.find(tv.time) == aggregationTimes.end() &&
          newTimes.find(tv.time) == newTimes.end())
      {
        no_redundant.emplace_back(tv);
        newTimes.insert(tv.time);
      }
      else
      {
        // std::cout << "REMOVE " << lTime << "\n";
      }
    }

    ts = no_redundant;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

TS::TimeSeriesPtr erase_redundant_timesteps(TS::TimeSeriesPtr ts,
                                            std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  FUNCTION_TRACE
  try
  {
    erase_redundant_timesteps(*ts, aggregationTimes);
    return ts;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

TS::TimeSeriesGroupPtr erase_redundant_timesteps(TS::TimeSeriesGroupPtr tsg,
                                                 std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  FUNCTION_TRACE
  try
  {
    for (auto& t : *tsg)
      erase_redundant_timesteps(t.timeseries, aggregationTimes);

    return tsg;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Check the size of a grid query result against the request limits
 *
 * A grid area or radius query returns every grid point inside the area,
 * so the number of locations is known only after the query has been
 * executed. Checking here prevents the result from being expanded into
 * the output tables.
 */
// ----------------------------------------------------------------------

void check_result_limits(const QueryServer::Query& gridQuery,
                         const TS::OutputData& outputData,
                         const TS::RequestLimits& limits)
{
  if (limits.maxlocations == 0 && limits.maxelements == 0)
    return;

  std::size_t locations = 0;
  std::size_t elements = 0;
  for (const auto& param : gridQuery.mQueryParameterList)
  {
    for (const auto& values : param.mValueList)
    {
      const std::size_t len = values->mValueList.getLength();
      locations = std::max(locations, len);
      elements += len;
    }
  }

  TS::check_request_limit(limits, locations, TS::RequestLimitMember::LOCATIONS);
  TS::check_request_limit(
      limits, elements + TS::number_of_elements(outputData), TS::RequestLimitMember::ELEMENTS);
}

// ----------------------------------------------------------------------
/*!
 * \brief Format the grid value coordinates for the @LON, @LAT, @LATLON and @LONLAT details
 *
 * Multiple coordinates are output as a bracketed list. A missing value is returned when
 * there are no grid values so that the time series stays aligned with the times.
 */
// ----------------------------------------------------------------------

TS::Value format_coordinates(const T::GridValueList& values,
                             const Fmi::ValueFormatter& formatter,
                             const std::string& detail)
{
  const uint vlen = values.getLength();
  if (vlen == 0)
    return TS::None();

  std::string output;
  if (vlen > 1)
    output += '[';

  for (uint v = 0; v < vlen; v++)
  {
    T::GridValue val;
    if (values.getGridValueByIndex(v, val))
    {
      // mX is the longitude and mY the latitude
      if (detail == "LON")
        output += formatter.format(val.mX, 7);
      else if (detail == "LAT")
        output += formatter.format(val.mY, 7);
      else if (detail == "LATLON")
        output += formatter.format(val.mY, 7) + ',' + formatter.format(val.mX, 7);
      else
        output += formatter.format(val.mX, 7) + ',' + formatter.format(val.mY, 7);
      if ((v + 1) < vlen)
        output += ' ';
    }
  }

  if (vlen > 1)
    output += ']';

  return output;
}
}  // namespace

GridInterface::GridInterface(Engine::Grid::Engine* engine,
                             const Fmi::TimeZones& timezones,
                             const TS::RequestLimits& requestLimits)
    : itsGridEngine(engine), itsTimezones(timezones), itsRequestLimits(requestLimits)
{
  FUNCTION_TRACE
  try
  {
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

bool GridInterface::isGridProducer(const std::string& producer)
{
  FUNCTION_TRACE
  try
  {
    return itsGridEngine->isGridProducer(producer);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

// Only the producers of the group being processed count: the other groups
// of a producer sequence (a;b) may use another data source
bool GridInterface::containsGridProducer(const AreaProducers& areaproducers)
{
  FUNCTION_TRACE
  try
  {
    for (const auto& producer : areaproducers)
      if (isGridProducer(producer))
        return true;
    return false;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

bool GridInterface::containsParameterWithGridProducer(const Query& masterquery)
{
  FUNCTION_TRACE
  try
  {
    const char replaceChar[] = {'(', ')', '{', '}', '[', ']', ';', ',', ' ', '/', '\\', '\0'};

    for (const auto& paramfunc : masterquery.poptions.parameterFunctions())
    {
      Spine::Parameter param = paramfunc.parameter;
      // printf("PARAM %s\n",param.name().c_str());

      const std::string& pname = param.name();
      std::size_t pos = 0;
      for (bool last = false; !last;)
      {
        const std::size_t new_pos = pname.find_first_of(replaceChar, pos);
        last = new_pos == std::string::npos;
        const std::string producer = last ? pname.substr(pos) : pname.substr(pos, new_pos - pos);
        if (!producer.empty() && isGridProducer(producer))
          return true;
        if (!last)
          pos = new_pos + 1;
      }
    }
    return false;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::getDataTimes(const AreaProducers& areaproducers,
                                 std::string& startTime,
                                 std::string& endTime)
{
  FUNCTION_TRACE
  try
  {
    startTime = "30000101T000000";
    endTime = "15000101T000000";

    std::shared_ptr<ContentServer::ServiceInterface> contentServer =
        itsGridEngine->getContentServer_sptr();
    for (const auto& producer : areaproducers)
    {
      std::vector<std::string> pnameList;
      itsGridEngine->getProducerNameList(producer, pnameList);

      for (const auto& pname : pnameList)
      {
        T::ProducerInfo producerInfo;
        if (itsGridEngine->getProducerInfoByName(pname, producerInfo))
        {
          std::set<std::string> contentTimeList;
          contentServer->getContentTimeListByProducerId(
              0, producerInfo.mProducerId, contentTimeList);
          if (!contentTimeList.empty())
          {
            std::string s = *contentTimeList.begin();
            std::string e = *contentTimeList.rbegin();

            if (s < startTime)
              startTime = s;

            if (e > endTime)
              endTime = e;

            return;
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// The generations selected by the query: the given analysis time, the latest or the
// oldest ready generation, or all ready generations. Missing generations are null.
std::vector<T::GenerationInfo*> select_query_generations(const QueryServer::Query& gridQuery,
                                                         T::GenerationInfoList& generationInfoList)
{
  std::vector<T::GenerationInfo*> generations;
  if (!gridQuery.mAnalysisTime.empty())
    generations.push_back(
        generationInfoList.getGenerationInfoByAnalysisTime(gridQuery.mAnalysisTime));
  else if ((gridQuery.mFlags & QueryServer::Query::Flags::LatestGeneration) != 0)
    generations.push_back(
        generationInfoList.getLastGenerationInfoByAnalysisTime(T::GenerationInfo::Status::Ready));
  else if ((gridQuery.mFlags & QueryServer::Query::Flags::OldestGeneration) != 0)
    generations.push_back(
        generationInfoList.getFirstGenerationInfoByAnalysisTime(T::GenerationInfo::Status::Ready));
  else
  {
    for (uint i = 0; i < generationInfoList.getLength(); i++)
    {
      auto* generationInfo = generationInfoList.getGenerationInfoByIndex(i);
      if (generationInfo != nullptr && generationInfo->mStatus == T::GenerationInfo::Status::Ready)
        generations.push_back(generationInfo);
    }
  }
  return generations;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Valid times of the generations the query would use
 *
 * The generations are selected like the QueryServer does it: the requested analysis time,
 * the newest or the oldest ready generation if so requested, otherwise all ready generations
 * combined. The first producer with such generations is used.
 */
// ----------------------------------------------------------------------

TS::TimeSeriesGeneratorOptions::TimeList GridInterface::getGenerationDataTimes(
    const QueryServer::Query& gridQuery, const AreaProducers& areaproducers)
{
  FUNCTION_TRACE
  try
  {
    // Producer names resolved from the producer aliases, or the requested producers as such

    std::vector<std::string> producerNames(gridQuery.mProducerNameList.begin(),
                                           gridQuery.mProducerNameList.end());
    if (producerNames.empty())
    {
      for (const auto& producer : areaproducers)
        itsGridEngine->getProducerNameList(producer, producerNames);
    }

    auto contentServer = itsGridEngine->getContentServer_sptr();

    for (const auto& producerName : producerNames)
    {
      T::ProducerInfo producerInfo;
      if (!itsGridEngine->getProducerInfoByName(producerName, producerInfo))
        continue;

      T::GenerationInfoList generationInfoList;
      if (contentServer->getGenerationInfoListByProducerId(
              0, producerInfo.mProducerId, generationInfoList) != 0)
        continue;

      // Selecting the generations. By default the QueryServer combines all generations

      std::vector<T::GenerationInfo*> generations =
          select_query_generations(gridQuery, generationInfoList);

      std::set<std::string> contentTimeList;
      for (const auto* generationInfo : generations)
      {
        std::set<std::string> generationTimes;
        if (generationInfo != nullptr &&
            contentServer->getContentTimeListByGenerationId(
                0, generationInfo->mGenerationId, generationTimes) == 0)
          contentTimeList.insert(generationTimes.begin(), generationTimes.end());
      }

      if (contentTimeList.empty())
        continue;

      auto times = std::make_shared<std::list<Fmi::DateTime>>();
      for (const auto& contentTime : contentTimeList)
        times->push_back(Fmi::date_time::from_time_t(utcTimeToTimeT(contentTime)));
      return times;
    }

    return {};
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set the query times of a data independent query from the producer's data
 *
 * With starttime=data, endtime=data or timestep=data the QueryServer derives the times from
 * the values of the data parameters. If only data independent parameters (lat, lon, sunrise,
 * elevation etc) are requested there are no such values, and the result would be empty. We
 * therefore generate the times from the valid times of the producer's generation just like
 * the querydata path does, and request the parameters at those explicit time steps.
 *
 * \return True if the query times were set
 */
// ----------------------------------------------------------------------

bool GridInterface::prepareDataIndependentQueryTimes(QueryServer::Query& gridQuery,
                                                     const Query& masterquery,
                                                     const AreaProducers& areaproducers,
                                                     const Fmi::TimeZonePtr& tz,
                                                     const Fmi::DateTime& latestTimeUTC)
{
  FUNCTION_TRACE
  try
  {
    const auto& toptions = masterquery.toptions;

    if (!toptions.startTimeData && !toptions.endTimeData &&
        toptions.mode != TS::TimeSeriesGeneratorOptions::DataTimes)
      return false;

    if (!is_data_independent_query(masterquery.poptions.parameters()))
      return false;

    auto dataTimes = getGenerationDataTimes(gridQuery, areaproducers);
    if (!dataTimes)
      return false;

    auto options = toptions;
    options.setDataTimes(dataTimes);

    // Skip the times already fetched by the previous producer in a request sequence
    for (const auto& t : TS::TimeSeriesGenerator::generate(options, tz, itsRequestLimits.maxtimes))
    {
      const auto utctime = t.utc_time();
      if (latestTimeUTC.is_not_a_date_time() || utctime > latestTimeUTC)
        gridQuery.mForecastTimeList.insert(toTimeT(utctime));
    }

    gridQuery.mSearchType = QueryServer::Query::SearchType::TimeSteps;
    if (!gridQuery.mForecastTimeList.empty())
    {
      gridQuery.mStartTime = *gridQuery.mForecastTimeList.begin();
      gridQuery.mEndTime = *gridQuery.mForecastTimeList.rbegin();
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::insertFileQueries(QueryServer::Query& query,
                                      const QueryServer::QueryStreamer_sptr& queryStreamer)
{
  FUNCTION_TRACE
  try
  {
    // Adding queries into the QueryStreamer. These queries fetch actual GRIB1/GRIB2 files
    // according to the file attribute definitions (query.mAttributeList). The queryStreamer sends
    // these queries to the queryServer and returns the results (= GRIB files) to the HTTP client.

    for (auto param = query.mQueryParameterList.begin(); param != query.mQueryParameterList.end();
         ++param)
    {
      for (auto val = param->mValueList.begin(); val != param->mValueList.end(); ++val)
      {
        QueryServer::Query newQuery;

        newQuery.mSearchType = QueryServer::Query::SearchType::TimeSteps;
        // newQuery.mProducerNameList;
        newQuery.mForecastTimeList.insert((*val)->mForecastTimeUTC);
        newQuery.mAttributeList = query.mAttributeList;
        newQuery.mCoordinateType = query.mCoordinateType;
        newQuery.mAreaCoordinates = query.mAreaCoordinates;
        newQuery.mRadius = query.mRadius;
        newQuery.mTimezone = query.mTimezone;
        newQuery.mStartTime = (*val)->mForecastTimeUTC;
        newQuery.mEndTime = (*val)->mForecastTimeUTC;
        newQuery.mTimesteps = 1;
        newQuery.mTimestepSizeInMinutes = 60;
        newQuery.mAnalysisTime = (*val)->mAnalysisTime;
        if ((*val)->mGeometryId > 0)
          newQuery.mGeometryIdList.insert((*val)->mGeometryId);

        newQuery.mLanguage = query.mLanguage;
        newQuery.mGenerationFlags = 0;
        newQuery.mFlags = 0;
        newQuery.mMaxParameterValues = 10;

        QueryServer::QueryParameter newParam;

        newParam.mId = param->mId;
        newParam.mType = QueryServer::QueryParameter::Type::GridFile;
        newParam.mLocationType = QueryServer::QueryParameter::LocationType::Geometry;
        newParam.mParam = param->mParam;
        newParam.mOrigParam = param->mOrigParam;
        newParam.mSymbolicName = param->mSymbolicName;
        newParam.mParameterKeyType = (*val)->mParameterKeyType;
        newParam.mParameterKey = (*val)->mParameterKey;
        newParam.mProducerName = param->mProducerName;
        newParam.mGeometryId = (*val)->mGeometryId;
        // newParam.mParameterLevelIdType = (*val)->mParameterLevelIdType;
        newParam.mParameterLevelId = (*val)->mParameterLevelId;
        newParam.mParameterLevel = (*val)->mParameterLevel;
        newParam.mForecastType = (*val)->mForecastType;
        newParam.mForecastNumber = (*val)->mForecastNumber;
        newParam.mAreaInterpolationMethod = param->mAreaInterpolationMethod;
        newParam.mTimeInterpolationMethod = param->mTimeInterpolationMethod;
        newParam.mLevelInterpolationMethod = param->mLevelInterpolationMethod;
        // newParam.mContourLowValues = param->mContourLowValues;
        // newParam.mContourHighValues = param->mContourHighValues;
        // newParam.mContourColors = param->mContourColors;
        newParam.mProducerId = (*val)->mProducerId;
        newParam.mGenerationFlags = (*val)->mGenerationFlags;
        newParam.mPrecision = param->mPrecision;
        newParam.mTemporary = param->mTemporary;
        newParam.mFunction = param->mFunction;
        newParam.mFunctionParams = param->mFunctionParams;
        newParam.mTimestepsBefore = param->mTimestepsBefore;
        newParam.mTimestepsAfter = param->mTimestepsAfter;
        newParam.mTimestepSizeInMinutes = param->mTimestepSizeInMinutes;
        newParam.mFlags = param->mFlags;

        newQuery.mQueryParameterList.emplace_back(newParam);

        queryStreamer->addQuery(newQuery);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

bool GridInterface::isValidDefaultRequest(
    const std::vector<uint>& defaultGeometries,
    const std::vector<std::vector<T::Coordinate>>& polygonPath,
    T::GeometryId_set& geometryIdList)
{
  try
  {
    // This method was needed when there was not enough data for serving requests without
    // producer definition (= default request). For example, we had data only in scandinavian
    // area and we could not serve requests outside of this area. This method was used in
    // order to check if we had any data in the requested location. Otherwise the request
    // was forwarded to the queryEngine.

    if (defaultGeometries.empty())
      return true;

    for (const auto& geom : defaultGeometries)
    {
      bool match = true;
      for (const auto& cList : polygonPath)
      {
        for (const auto& coordinate : cList)
        {
          double grid_i = ParamValueMissing;
          double grid_j = ParamValueMissing;
          if (!Identification::gridDef.getGridPointByGeometryIdAndLatLonCoordinates(
                  geom, coordinate.y(), coordinate.x(), grid_i, grid_j))
            match = false;
        }
      }

      if (match)
        geometryIdList.insert(geom);
    }

    return !geometryIdList.empty();
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// Local time of a time given in UTC or in local time
Fmi::LocalDateTime makeLocalDateTime(const Fmi::DateTime& time, const Fmi::TimeZonePtr& tz, bool is_utc)
{
  if (is_utc)
    return Fmi::LocalDateTime(time, tz);
  return Fmi::LocalDateTime(time.date(), time.time_of_day(), tz);
}

// The start time rounded to the next valid timestep. I.e. the time-step query
// must start from the valid timestep, which are counted from the beginning of
// the day (by using localtime).
Fmi::LocalDateTime roundUpToTimestep(const Fmi::LocalDateTime& startTime,
                                     TS::TimeSeriesGeneratorOptions::Mode mode,
                                     uint step)
{
  Fmi::DateTime startT = startTime.local_time();
  unsigned seconds = startT.time_of_day().total_seconds();

  uint tstep = step;
  if (mode == TS::TimeSeriesGeneratorOptions::GraphTimes)
    tstep = 3600;

  seconds = tstep * ((seconds + tstep - 1) / tstep);
  return Fmi::LocalDateTime(startT.date(), Fmi::Seconds(seconds), startTime.zone());
}

// Flags and limits of a time-range request: the start or the end time
// depends on the data, or the data timesteps are wanted
void prepareTimeRangeQuery(QueryServer::Query& gridQuery,
                           const Query& masterquery,
                           uint steps,
                           uint step,
                           bool daylightSavingEnds,
                           bool continuesPrevious,
                           Fmi::LocalDateTime& grid_startTime,
                           Fmi::LocalDateTime& grid_endTime)
{
  // This is a time-range request, which means that
  //
  //   1) we do not know the actual start time or the end time of the request
  //      because they depend on the actual data (startTime == data ||  endtime == data).
  //      This means that we cannot count timesteps in advance. I.e. the Grid-engine/QueryServer
  //      should count these steps if needed.
  //
  //      or
  //
  //   2) we should fetch all data between the given interval and using their original
  //      timestamps (timestep == data) instead on predefined timesteps.

  if (masterquery.toptions.startTimeData)
  {
    // startTime is "data", which means that we should read all the data from the beginning
    gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::StartTimeFromData;
    grid_startTime = y1900; // "19000101T000000";

    if (!masterquery.toptions.endTimeData  &&  masterquery.toptions.mode != TS::TimeSeriesGeneratorOptions::DataTimes)
      gridQuery.mTimesteps = steps;
  }

  if (masterquery.toptions.endTimeData)
  {
    // endTime is "data", which means that we should read all the data to the end
    gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::EndTimeFromData;
    grid_endTime = y2100;
  }

  if (masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::DataTimes)
  {
    gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::TimeStepIsData;

    if (masterquery.toptions.startTimeData  && masterquery.toptions.endTimeData)
      gridQuery.mTimesteps = 0;
  }

  if (masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::GraphTimes)
  {
    gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::TimeStepIsData |
                       QueryServer::Query::Flags::ForceStartTime;
  }

  if (masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::TimeSteps)
  {
    gridQuery.mTimesteps = 0;
    gridQuery.mTimestepSizeInMinutes = step / 60;
  }

  if (continuesPrevious)
  {
    // This is a request which start time is that same as the end time of the previous
    // requests. That's why we should inform the QueryServer that it should ignore
    // the first time step (because the previous query has already fetched that time).
    // We are using flags, because we do not know what will be the next time in
    // the sequence. I.e. we do not the correct start time.

    gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::StartTimeNotIncluded;
  }

  gridQuery.mSearchType = QueryServer::Query::SearchType::TimeRange;

  if (masterquery.toptions.timeSteps && *masterquery.toptions.timeSteps > 0)
  {
    gridQuery.mMaxParameterValues = *masterquery.toptions.timeSteps;
    if (daylightSavingEnds)
      gridQuery.mMaxParameterValues++;

    gridQuery.mTimesteps = gridQuery.mMaxParameterValues;
    if (grid_startTime == grid_endTime)
      grid_endTime = y2100; // "21000101T000000"
  }
}

// Should timestep s be in the time-step request?
bool acceptTimestep(const Query& masterquery,
                    const Fmi::DateTime& s,
                    const Fmi::TimeZonePtr& tz,
                    const Fmi::LocalDateTime& latestTime,
                    const Fmi::LocalDateTime& startTime)
{
  bool additionOk = true;
  const Fmi::LocalDateTime sLoc(s, tz);

  if (latestTime != startTime.utc_time() && s <= latestTime.utc_time())
    additionOk = false;

  if (additionOk && !masterquery.toptions.timeList.empty())
  {
    // If we have a list of predefined hours (for example, hour=4,8,12) the we should
    // ignore timesteps that does not match these hours. These hours are defined in
    // localtime and that's why need to convert UTC timesteps back to localtimes.

    const Fmi::TimeDuration part = sLoc.local_time().time_of_day();
    const int hours = part.hours();
    const int minutes = part.minutes();
    uint idx = hours * 100 + minutes;
    if (masterquery.toptions.timeList.find(idx) == masterquery.toptions.timeList.end())
      additionOk = false;
  }

  if (additionOk && !masterquery.toptions.days.empty())
  {
    auto d = sLoc.local_time().date().day();
    if (masterquery.toptions.days.find(d) == masterquery.toptions.days.end())
      additionOk = false;
  }
  return additionOk;
}

// Generate the valid timesteps of a time-step request
void generateTimesteps(QueryServer::Query& gridQuery,
                       const Query& masterquery,
                       const Fmi::LocalDateTime& grid_startTime,
                       const Fmi::LocalDateTime& grid_endTime,
                       const Fmi::TimeZonePtr& tz,
                       uint steps,
                       uint step,
                       bool daylightSavingEnds,
                       const Fmi::LocalDateTime& latestTime,
                       const Fmi::LocalDateTime& startTime,
                       const TS::RequestLimits& limits)
{
  // Hard safety limit like in the time series generator, maxtimes may be disabled
  const std::size_t max_generated_timesteps = 10ULL * 1000 * 1000;

  Fmi::DateTime s = grid_startTime.utc_time();
  Fmi::DateTime e = grid_endTime.utc_time();

  if (masterquery.toptions.timeSteps)
  {
    if (daylightSavingEnds)
      steps = steps + 3600 / step;
    e = s + Fmi::Seconds(steps * step);
  }

  if (!masterquery.toptions.timeList.empty())
  {
    step = 60;
    if (masterquery.toptions.timeSteps && *masterquery.toptions.timeSteps > 0)
      e = s + Fmi::Hours(10 * 365 * 24);
  }

  uint stepCount = 0;
  while (s <= e)
  {
    const bool additionOk = acceptTimestep(masterquery, s, tz, latestTime, startTime);

    if (additionOk)
    {
      stepCount++;
      gridQuery.mForecastTimeList.insert(toTimeT(s));

      // An explicit timesteps= count stops the loop and has been validated already
      if (!masterquery.toptions.timeSteps)
        TS::check_request_limit(limits, stepCount, TS::RequestLimitMember::TIMESTEPS);
      if (stepCount > max_generated_timesteps)
        throw Fmi::Exception(BCP, "Too many time steps requested")
            .addParameter("maximum", std::to_string(max_generated_timesteps));

      if (masterquery.toptions.timeSteps && stepCount == steps)
        s = e;
    }
    s = s + Fmi::Seconds(step);
  }
}
}  // namespace

void GridInterface::prepareQueryTimes(QueryServer::Query& gridQuery,
                                      const Query& masterquery,
                                      const AreaProducers& areaproducers,
                                      const Spine::LocationPtr& loc)
{
  FUNCTION_TRACE
  try
  {
    // Timezone according to the requested location.

    std::string timezoneName = loc->timezone;
    Fmi::TimeZonePtr tz = itsTimezones.time_zone_from_string(loc->timezone);

    // If the query contains a specific timezone definition then we should use it instead of
    // the location based time zone.

    if (masterquery.timezone != "localtime")
    {
      timezoneName = masterquery.timezone;
      tz = itsTimezones.time_zone_from_string(timezoneName);
    }

    // These boolean variables define if the start time and the end time is defined in UTC.

    bool startTimeUTC = masterquery.toptions.startTimeUTC;
    bool endTimeUTC = masterquery.toptions.endTimeUTC;

    // The original start time and the end time of the query
    Fmi::LocalDateTime startTime = makeLocalDateTime(masterquery.toptions.startTime, tz, startTimeUTC);
    Fmi::LocalDateTime endTime = makeLocalDateTime(masterquery.toptions.endTime, tz, endTimeUTC);

    // These variables will contain the actual start time and end time used in grid-query after
    // we have fixed and checked some things.

    Fmi::LocalDateTime grid_startTime = startTime;
    Fmi::LocalDateTime grid_endTime = endTime;

    // Number of the requested timesteps.

    uint steps = 24;
    if (masterquery.toptions.timeSteps)
      steps = *masterquery.toptions.timeSteps;

    // Size of the requested timestep in seconds.

    uint step = 3600;
    if (masterquery.toptions.timeStep && *masterquery.toptions.timeStep != 0)
      step = *masterquery.toptions.timeStep * 60;

    // The start time of the query is rounded to the next valid timestep. I.e. the
    // time-step query must start from the valid timestep, which are counted
    // from the beginning of the day (by using localtime).

    if (masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::TimeSteps ||
        masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::FixedTimes ||
        masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::GraphTimes)
      grid_startTime = roundUpToTimestep(startTime, masterquery.toptions.mode, step);

    // If the daylight saving time is in the request time interval then we need
    // to add an extra hour to the end time of the query.

    bool daylightSavingEnds = grid_startTime.dst_on() and not grid_endTime.dst_on();
    if (daylightSavingEnds)
    {
      if (masterquery.toptions.timeSteps && *masterquery.toptions.timeSteps != 0)
      {
        // Adding one hour to the end time because of the daylight saving.

        auto ptime = grid_endTime;
        ptime = ptime + Fmi::Hours(1);
        grid_endTime = ptime;
      }
    }

    // This is a request in a request sequence. The start time in this case is the same as
    // the end time of the previous request.

    // FIXME: masterquery.latestTimestamp can be in UTC or localtime depending on startTimeUTC
    //        That causes problem when lastTimestep happens to be exactly at change from DST to
    //        normal time (requires changes in Query.cpp and probably somewhere else).

    Fmi::LocalDateTime latestTime = makeLocalDateTime(masterquery.latestTimestep, tz, startTimeUTC);
    Fmi::DateTime latestTimeUTC = latestTime.utc_time();

    if (prepareDataIndependentQueryTimes(
            gridQuery,
            masterquery,
            areaproducers,
            tz,
            (latestTime != startTime ? latestTimeUTC : Fmi::DateTime::NOT_A_DATE_TIME)))
      return;

    if (latestTime != startTime)
      grid_startTime = latestTime;

    // At this point we should know the actual start and end times of the request.

    if (masterquery.toptions.days.empty() &&
        (masterquery.toptions.startTimeData || masterquery.toptions.endTimeData ||
         masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::DataTimes ||
         masterquery.toptions.mode == TS::TimeSeriesGeneratorOptions::GraphTimes))
    {
      prepareTimeRangeQuery(gridQuery,
                            masterquery,
                            steps,
                            step,
                            daylightSavingEnds,
                            latestTime != startTime,
                            grid_startTime,
                            grid_endTime);
    }
    else
    {
      // This is a time-step request, which means that we should generate valid timesteps

      generateTimesteps(gridQuery,
                        masterquery,
                        grid_startTime,
                        grid_endTime,
                        tz,
                        steps,
                        step,
                        daylightSavingEnds,
                        latestTime,
                        startTime,
                        itsRequestLimits);
    }

    gridQuery.mStartTime = (grid_startTime.utc_time() - y1970).total_seconds();
    gridQuery.mEndTime = (grid_endTime.utc_time() - y1970).total_seconds();
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::prepareProducer(QueryServer::Query& gridQuery,
                                    const Query& masterquery,
                                    int origLevelId,
                                    const AreaProducers& areaproducers,
                                    int& levelId,
                                    int& geometryId)
{
  FUNCTION_TRACE
  try
  {
    levelId = origLevelId;
    geometryId = -1;

    // Producers
    for (const auto& areaproducer : areaproducers)
    {
      std::string producerName = itsGridEngine->getProducerAlias(areaproducer, levelId);

      Engine::Grid::ParameterDetails_vec parameters;
      itsGridEngine->getParameterDetails(producerName, parameters);

      for (const auto& param : parameters)
      {
        if (masterquery.leveltype.empty() && levelId < 0 && !param.mLevelId.empty())
          levelId = toInt32(param.mLevelId);

        if (!param.mGeometryId.empty())
          geometryId = toInt32(param.mGeometryId);

        if (!param.mProducerName.empty())
          gridQuery.mProducerNameList.emplace_back(param.mProducerName);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::prepareGeneration(QueryServer::Query& gridQuery,
                                      const Query& masterquery,
                                      bool& sameParamAnalysisTime)
{
  FUNCTION_TRACE
  try
  {
    // Generations: Enabling all generations
    gridQuery.mGenerationFlags = 0;

    if (masterquery.origintime)
    {
      if (masterquery.origintime == Fmi::DateTime(Fmi::DateTime::POS_INFINITY))
      {
        // Generation: latest, newest
        gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::LatestGeneration;
      }
      else if (masterquery.origintime == Fmi::DateTime(Fmi::DateTime::NEG_INFINITY))
      {
        // Generation: oldest
        gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::OldestGeneration;
      }
      else
      {
        gridQuery.mAnalysisTime = Fmi::to_iso_string(*masterquery.origintime);
      }
    }

    gridQuery.mAttributeList = masterquery.attributeList;

    T::Attribute* attr = masterquery.attributeList.getAttribute("query.analysisTime");
    if (attr != nullptr)
    {
      // This attribute forces that all requested parameters have the same origintime/analysisTime
      // (attr=query.analysisTime:same)

      if (strcasecmp(attr->mValue.c_str(), "same") == 0)
        gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::SameAnalysisTime;
    }

    attr = masterquery.attributeList.getAttribute("analysisTime.status");
    if (attr != nullptr)
    {
      // This attribute enables requesting parameters from generations that are not yet ready
      // (attr=analysisTime.status:any)

      if (strcasecmp(attr->mValue.c_str(), "any") == 0)
        gridQuery.mFlags = gridQuery.mFlags | QueryServer::Query::Flags::AcceptNotReadyGenerations;
    }

    sameParamAnalysisTime = false;
    attr = masterquery.attributeList.getAttribute("param.analysisTime");
    if (attr != nullptr)
    {
      if (strcasecmp(attr->mValue.c_str(), "same") == 0)
        sameParamAnalysisTime = true;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

bool GridInterface::isBuildInParameter(const char* parameter)
{
  FUNCTION_TRACE
  try
  {
    const char* buildIdParameters[] = {
        "origintime", "modtime", "mtime", "level", "lat", "lon", "latlon", "lonlat", "@", nullptr};

    int c = 0;
    while (buildIdParameters[c] != nullptr)
    {
      if (strncasecmp(buildIdParameters[c], parameter, strlen(buildIdParameters[c])) == 0)
        return true;
      c++;
    }
    return AdditionalParameters::isAdditionalParameter(parameter);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::prepareLocation(QueryServer::Query& gridQuery,
                                    const Query& masterquery,
                                    const Spine::LocationPtr& loc,
                                    const T::GeometryId_set& geometryIdList,
                                    const std::vector<std::vector<T::Coordinate>>& polygonPath,
                                    uchar& locationType)
{
  FUNCTION_TRACE
  try
  {
    gridQuery.mLanguage = masterquery.language;
    gridQuery.mGeometryIdList = geometryIdList;

    gridQuery.mAreaCoordinates = polygonPath;
    gridQuery.mRadius = loc->radius;

    locationType = QueryServer::QueryParameter::LocationType::Point;
    switch (loc->type)
    {
      case Spine::Location::Place:
      case Spine::Location::CoordinatePoint:
        if (loc->radius == 0)
          locationType = QueryServer::QueryParameter::LocationType::Point;
        else
          locationType = QueryServer::QueryParameter::LocationType::Circle;
        break;

      case Spine::Location::Wkt:
      {
        OGRwkbGeometryType geomType =
            masterquery.wktGeometries.getGeometry(loc->name)->getGeometryType();

        switch (geomType)
        {
          case wkbMultiLineString:
          case wkbMultiPoint:
          case wkbLineString:
            locationType = QueryServer::QueryParameter::LocationType::Path;
            break;

          default:
            locationType = QueryServer::QueryParameter::LocationType::Polygon;
            break;
        }
      }
      break;

      case Spine::Location::Area:
      case Spine::Location::BoundingBox:
        locationType = QueryServer::QueryParameter::LocationType::Polygon;
        break;

      case Spine::Location::Path:
        locationType = QueryServer::QueryParameter::LocationType::Path;
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// Copy the level, level type, forecast type and number, and the geometry
// from the producer's parameter definition when they are given
void applyParameterDetails(QueryServer::QueryParameter& qp, const Engine::Grid::ParameterDetails& d)
{
  if (d.mLevel > "")
    qp.mParameterLevel = toInt32(d.mLevel);

  if (d.mLevelId > "")
    qp.mParameterLevelId = toInt32(d.mLevelId);

  if (d.mForecastType > "")
    qp.mForecastType = toInt32(d.mForecastType);

  if (d.mForecastNumber > "")
    qp.mForecastNumber = toInt32(d.mForecastNumber);

  if (d.mGeometryId > "")
  {
    qp.mProducerName = d.mProducerName;
    qp.mGeometryId = toInt32(d.mGeometryId);
  }
}

// Aggregation intervals of a parameter with a time series function
void setAggregationIntervals(QueryServer::QueryParameter& qParam,
                             const Query& masterquery,
                             const std::string& name)
{
  qParam.mFlags = qParam.mFlags | TimeseriesFunctionFlag;
  if (masterquery.maxAggregationIntervals.find(name) == masterquery.maxAggregationIntervals.end())
    return;

  uint aggregationIntervalBehind = masterquery.maxAggregationIntervals.at(name).behind;
  uint aggregationIntervalAhead = masterquery.maxAggregationIntervals.at(name).ahead;

  if (aggregationIntervalBehind > 0 || aggregationIntervalAhead > 0)
  {
    qParam.mTimestepsBefore = aggregationIntervalBehind / 60;
    qParam.mTimestepsAfter = aggregationIntervalAhead / 60;
    qParam.mTimestepSizeInMinutes = 60;
    qParam.mFlags = qParam.mFlags | QueryServer::QueryParameter::Flags::AggregationParameter;
  }
}

// Level type from the leveltype option: pressure, model or a numeric id
void applyLevelType(QueryServer::QueryParameter& qParam, const std::string& leveltype)
{
  if (strcasecmp(leveltype.c_str(), "pressure") == 0)
    qParam.mParameterLevelId = 2;
  else if (strcasecmp(leveltype.c_str(), "model") == 0)
    qParam.mParameterLevelId = 3;
  else if (isdigit(*(leveltype.c_str())))
    qParam.mParameterLevelId = toInt32(leveltype);
}

// If the geometry and the level type is unknown, then we need to searching these details
// from the producer's parameter definition file.
void applyProducerParameterDetails(Engine::Grid::Engine& gridEngine,
                                   const std::string& areaproducer,
                                   int levelId,
                                   QueryServer::QueryParameter& qParam,
                                   Engine::Grid::ParameterDetails_vec& parameters)
{
  std::string producerName = areaproducer;
  producerName = gridEngine.getProducerName(producerName);
  producerName = gridEngine.getProducerAlias(producerName, levelId);

  std::string key = producerName + ";" + qParam.mParam;

  gridEngine.getParameterDetails(producerName, qParam.mParam, parameters);

  size_t len = parameters.size();
  if (len > 0 && strcasecmp(parameters[0].mProducerName.c_str(), key.c_str()) != 0)
    applyParameterDetails(qParam, parameters[0]);
}

// Level conversions of the query mode (0 = levels, 1 = pressures, 2 = heights)
void applyLevelMode(QueryServer::QueryParameter& qParam, uint mode)
{
  switch (mode)
  {
    case 0:
      if (qParam.mParameterLevelId == 2)
      {
        // Grib uses Pa and querydata hPa, so we have to convert the value.
        qParam.mParameterLevel = C_INT(qParam.mParameterLevel * 100);
        //qParam.mFlags |= QueryServer::QueryParameter::Flags::PressureLevels;
      }
      break;

    case 1:
      qParam.mParameterLevelId = 2;
      // Grib uses Pa and querydata hPa, so we have to convert the value.
      qParam.mParameterLevel = C_INT(qParam.mParameterLevel * 100);
      qParam.mFlags |= QueryServer::QueryParameter::Flags::PressureLevels;
      break;

    case 2:
      //qParam.mParameterLevelId = 0;
      qParam.mFlags |= QueryServer::QueryParameter::Flags::MetricLevels;
      break;
    default:
      break;
  }
}

// The producer parameter definition file might contain some alternative mappings for some
// parameters. The idea is that when the primary mappings does not return any data then
// there might be a secondary mapping that returns data.
void addAlternativeParameters(QueryServer::Query& gridQuery,
                              const QueryServer::QueryParameter& qParam,
                              const Engine::Grid::ParameterDetails_vec& parameters,
                              uint& idx)
{
  const size_t len = parameters.size();
  for (uint t = 1; t < len; t++)
  {
    QueryServer::QueryParameter qp(qParam);
    qp.mId = idx;
    qp.mPrecision = qParam.mPrecision;
    qp.mFlags |= QueryServer::QueryParameter::Flags::AlternativeParameter;
    if ((t + 1) < len)
      qp.mAlternativeParamId = idx + 1;
    else
      qp.mAlternativeParamId = 0;

    applyParameterDetails(qp, parameters[t]);

    gridQuery.mQueryParameterList.emplace_back(qp);
    idx++;
  }
}
}  // namespace

namespace
{
// Identity, flags, precision, level type and geometry of a new query parameter
void initQueryParameter(QueryServer::QueryParameter& qParam,
                        const Query& masterquery,
                        uint gIdx,
                        uchar locationType,
                        bool sameParamAnalysisTime,
                        int levelId,
                        int geometryId)
{
  qParam.mId = gIdx;
  qParam.mLocationType = locationType;

  if (strcasecmp(masterquery.format.c_str(), "INFO") == 0)
    qParam.mFlags = QueryServer::QueryParameter::Flags::NoReturnValues;

  if (sameParamAnalysisTime)
    qParam.mFlags = qParam.mFlags | QueryServer::QueryParameter::Flags::SameAnalysisTime;

  if (gIdx < masterquery.precisions.size())
    qParam.mPrecision = masterquery.precisions[gIdx];

  if (levelId > 0)
    qParam.mParameterLevelId = levelId;

  if (geometryId > 0)
    qParam.mGeometryId = geometryId;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Set the name, the alias resolved name and the key type of a query parameter
 */
// ----------------------------------------------------------------------

void GridInterface::setParameterName(QueryServer::QueryParameter& qParam, const Spine::Parameter& param)
{
  try
  {
    std::string pname = param.originalName();
    qParam.mOrigParam = pname;

    itsGridEngine->getParameterAlias(pname, pname);
    qParam.mParam = pname;

    // The parameter has ".raw" ending then there should be no area interpolation.

    auto pos = qParam.mParam.find(".raw");
    if (pos != std::string::npos)
    {
      qParam.mAreaInterpolationMethod = T::AreaInterpolationMethod::Nearest;
      qParam.mParam.erase(pos, 4);
    }

    qParam.mSymbolicName = qParam.mParam;
    qParam.mParameterKey = qParam.mParam;

    // Testing if the parameter is a build-in parameter (not actual data parameter).

    if (isBuildInParameter(qParam.mSymbolicName.c_str()))
      qParam.mParameterKeyType = T::ParamKeyTypeValue::BUILD_IN;

    // Numeric parameter is a newbase id:

    if (Fmi::stoi_opt(qParam.mParam))
      qParam.mParameterKeyType = T::ParamKeyTypeValue::NEWBASE_ID;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::prepareQueryParameters(QueryServer::Query& gridQuery,
                                           const Query& masterquery,
                                           uint mode,
                                           int levelId,
                                           int geometryId,
                                           uchar locationType,
                                           bool sameParamAnalysisTime,
                                           double origLevel,
                                           const AreaProducers& areaproducers)
{
  FUNCTION_TRACE
  try
  {
    // Converting parameter information into parameter objects that are used by the
    // grid-engine/QueryServer.

    uint idx = 0;
    uint gIdx = 0;

    for (auto paramfunc = masterquery.poptions.parameterFunctions().begin();
         paramfunc != masterquery.poptions.parameterFunctions().end();
         ++paramfunc)
    {
      Spine::Parameter param = paramfunc->parameter;

      // Defining a query parameter object that is used by the grid-engine/QueryServer
      QueryServer::QueryParameter qParam;

      initQueryParameter(
          qParam, masterquery, gIdx, locationType, sameParamAnalysisTime, levelId, geometryId);

      setParameterName(qParam, param);

      // Aggregation intervals:

      if ((paramfunc->functions.innerFunction.exists() || paramfunc->functions.outerFunction.exists()))
        setAggregationIntervals(qParam, masterquery, param.name());

      // Level type.

      if (qParam.mParameterLevelId <= 0 && !masterquery.leveltype.empty())
        applyLevelType(qParam, masterquery.leveltype);

      // It's good to realize that the request does not always contain the parameter level type.
      // That's because earlier the producer name defines details related to the parameter geometry
      // or the level type. Nowadays we prefer that all essential information is encoded into
      // the requested parameter (For example, T-K:ECG:1008:6:2).

      // If the geometry and the level type is unknown, then we need to searching these details
      // from the producer's parameter definition file. Otherwise we cannot know the exact details
      // needed in order to fetch correct data.

      Engine::Grid::ParameterDetails_vec parameters;

      for (const auto& areaproducer : areaproducers)
        applyProducerParameterDetails(*itsGridEngine, areaproducer, levelId, qParam, parameters);

      applyLevelMode(qParam, mode);

      if (qParam.mParameterLevel < 0)
        qParam.mParameterLevel = origLevel;

      size_t len = parameters.size();
      if (len > 1)
        qParam.mAlternativeParamId = idx + 1;

      gridQuery.mQueryParameterList.emplace_back(qParam);
      idx++;
      gIdx++;

      if (len > 1)
        addAlternativeParameters(gridQuery, qParam, parameters, idx);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::prepareGridQuery(QueryServer::Query& gridQuery,
                                     const Query& masterquery,
                                     uint mode,
                                     int origLevelId,
                                     double origLevel,
                                     const AreaProducers& areaproducers,
                                     const Spine::TaggedLocation& /* tloc */,
                                     const Spine::LocationPtr& loc,
                                     const T::GeometryId_set& geometryIdList,
                                     const std::vector<std::vector<T::Coordinate>>& polygonPath)
{
  FUNCTION_TRACE
  try
  {
    int levelId = origLevelId;
    int geometryId = -1;
    bool sameParamAnalysisTime = false;
    uchar locationType = 0;

    prepareProducer(gridQuery, masterquery, origLevelId, areaproducers, levelId, geometryId);
    prepareGeneration(gridQuery, masterquery, sameParamAnalysisTime);
    prepareLocation(gridQuery, masterquery, loc, geometryIdList, polygonPath, locationType);
    prepareQueryTimes(gridQuery, masterquery, areaproducers, loc);
    prepareQueryParameters(gridQuery,
                           masterquery,
                           mode,
                           levelId,
                           geometryId,
                           locationType,
                           sameParamAnalysisTime,
                           origLevel,
                           areaproducers);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

int GridInterface::getParameterIndex(QueryServer::Query& gridQuery, const std::string& param)
{
  FUNCTION_TRACE
  try
  {
    size_t pLen = gridQuery.mQueryParameterList.size();
    for (size_t p = 0; p < pLen; p++)
    {
      if (strcasecmp(gridQuery.mQueryParameterList[p].mParam.c_str(), param.c_str()) == 0 ||
          strcasecmp(gridQuery.mQueryParameterList[p].mSymbolicName.c_str(), param.c_str()) == 0)
        return p;
    }
    return -1;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::findLevelId(const Query& masterquery,
                                const AreaProducers& areaproducers,
                                int& levelId,
                                std::string& geometryIdStr)
{
  FUNCTION_TRACE
  try
  {
    levelId = -1;

    // Checking if the level type is defined in the request.

    if (strcasecmp(masterquery.leveltype.c_str(), "pressure") == 0)
    {
      levelId = 2;
    }
    else if (strcasecmp(masterquery.leveltype.c_str(), "model") == 0)
    {
      levelId = 3;
    }

    // Checking it the level type is defined in the producer's alias definition.

    if (areaproducers.size() == 1 && masterquery.pressures.empty() && masterquery.heights.empty())
    {
      std::string producerName = *areaproducers.begin();
      if (masterquery.leveltype.empty())
      {
        // The level type is empty. Maybe it is included into producer's alias definition.

        Engine::Grid::ParameterDetails_vec parameters;
        itsGridEngine->getParameterDetails(producerName, parameters);

        size_t len = parameters.size();
        for (size_t t = 0; t < len; t++)
        {
          if (masterquery.leveltype.empty() && levelId < 0)
          {
            if (parameters[t].mLevelId > "")
            {
              // It seems that the preferred level id is included into the producer alias
              // definition.

              levelId = toInt32(parameters[t].mLevelId);
            }

            if (parameters[t].mGeometryId > "")
            {
              // The producer's alias definition contains also geometry definition. Let's pick it
              // for later use.

              geometryIdStr = parameters[t].mGeometryId;
            }
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// Pressure levels (Pa, in reverse order) of the producer
void producerPressureLevels(Engine::Grid::Engine& gridEngine,
                            const std::string& producerName,
                            std::set<double>& tmpLevels,
                            std::vector<double>& levels)
{
  gridEngine.getProducerParameterLevelList(producerName, 2, 0.01, tmpLevels);
  for (auto lev = tmpLevels.rbegin(); lev != tmpLevels.rend(); ++lev)
    levels.emplace_back(*lev*100);
}

// Model levels of the producer
void producerModelLevels(Engine::Grid::Engine& gridEngine,
                         const std::string& producerName,
                         std::set<double>& tmpLevels,
                         std::vector<double>& levels)
{
  gridEngine.getProducerParameterLevelList(producerName, 3, 1, tmpLevels);
  for (const auto& lev : tmpLevels)
    levels.emplace_back(lev);
}

// All levels of the level type from the producer. Without a level type the
// levels of the producer's only level type are used.
void producerLevels(Engine::Grid::Engine& gridEngine,
                    const std::string& producerName,
                    int levelId,
                    bool noLevelType,
                    std::set<double>& tmpLevels,
                    std::vector<double>& levels)
{
  if (levelId == 2)
  {
    // Fetching pressure levels.
    producerPressureLevels(gridEngine, producerName, tmpLevels, levels);
  }
  else if (levelId == 3)
  {
    // Fetching model levels
    producerModelLevels(gridEngine, producerName, tmpLevels, levels);
  }
  else if (noLevelType)
  {
    std::set<T::ParamLevelId> levelIdList;
    gridEngine.getProducerParameterLevelIdList(producerName, levelIdList);
    if (levelIdList.size() != 1)
      return;

    // The producer supports only one level type
    auto levId = *levelIdList.begin();
    switch (levId)
    {
      case 2:  // Pressure level
        producerPressureLevels(gridEngine, producerName, tmpLevels, levels);
        break;

      case 3:  // model
        producerModelLevels(gridEngine, producerName, tmpLevels, levels);
        break;
      default:
        break;
    }
  }
}

// The levels listed in the request
void requestLevels(const Query& masterquery, int levelId, std::vector<double>& levels)
{
  if (levelId == 2)
  {
    // If the level type is "pressure" then we should use these levels in reverse order.
    for (auto level = masterquery.levels.rbegin(); level != masterquery.levels.rend(); ++level)
      levels.emplace_back((double)(*level*100));
  }
  else
  {
    // Copying levels from the request.
    for (const auto& level : masterquery.levels)
      levels.emplace_back((double)level);
  }
}
}  // namespace

void GridInterface::findLevels(const Query& masterquery,
                               const AreaProducers& areaproducers,
                               uint mode,
                               int& levelId,
                               std::vector<double>& levels)
{
  FUNCTION_TRACE
  try
  {
    std::set<double> tmpLevels;

    switch (mode)
    {
      case 0:
        if (masterquery.levels.empty())
        {
          // There are no levels listen in the request. However, if the level type is defined, then
          // we should deliver all levels from the current level type from the given producer.

          if (areaproducers.size() == 1 && masterquery.pressures.empty() &&
              masterquery.heights.empty())
          {
            std::string producerName = *areaproducers.begin();

            producerLevels(
                *itsGridEngine, producerName, levelId, masterquery.leveltype.empty(), tmpLevels, levels);
          }

          if (tmpLevels.empty() && masterquery.pressures.empty() && masterquery.heights.empty())
            levels.emplace_back(-1);
        }
        else
        {
          // There are levels listed in the request.
          requestLevels(masterquery, levelId, levels);
        }
        break;

      case 1:  // OP
        levelId = 2;
        for (const auto& level : masterquery.pressures)
          levels.emplace_back((double)level*100);
        break;

      case 2:
        if (levelId == 2)
          levelId = 0;

        for (auto level : masterquery.heights)
          levels.push_back(static_cast<double>(level));
        break;
      default:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// Append the coordinates of the grid values
void append_grid_coordinates(T::GridValueList& valueList, T::Coordinate_vec& coordinates)
{
  uint len = valueList.getLength();
  for (uint v = 0; v < len; v++)
  {
    T::GridValue val;
    if (valueList.getGridValueByIndex(v, val))
      coordinates.emplace_back(val.mX, val.mY);
  }
}

// Test whether the values were added only for aggregation
bool is_aggregation_value(const QueryServer::ParameterValues& values)
{
  return (values.mFlags & QueryServer::ParameterValues::Flags::AggregationValue) != 0;
}
}  // namespace

void GridInterface::exteractCoordinatesAndAggrecationTimes(
    const std::shared_ptr<QueryServer::Query>& gridQuery,
    const Fmi::TimeZonePtr& tz,
    T::Coordinate_vec& coordinates,
    std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  FUNCTION_TRACE
  try
  {
    bool timezoneIsUTC = false;
    if (!tz || tz.is_utc())
      timezoneIsUTC = true;

    int pLen = C_INT(gridQuery->mQueryParameterList.size());
    for (int p = 0; p < pLen; p++)
    {
      uint tLen = gridQuery->mQueryParameterList[p].mValueList.size();
      if (tLen > 0)
      {
        std::string prevLocalTime;
        for (uint t = 0; t < tLen; t++)
        {
          auto dt = Fmi::date_time::from_time_t(
              gridQuery->mQueryParameterList[p].mValueList[t]->mForecastTimeUTC);
          Fmi::LocalDateTime queryTime(dt, tz);
          std::string lt = Fmi::to_iso_string(queryTime.local_time());

          if (is_aggregation_value(*gridQuery->mQueryParameterList[p].mValueList[t]) ||
              (!timezoneIsUTC && prevLocalTime == lt))
          {
            // This value is added for aggregation or it has same localtime
            // as the previous timestep. We should remove it after aggregation.

            aggregationTimes.insert(queryTime);
          }

          if (coordinates.empty())
            append_grid_coordinates(gridQuery->mQueryParameterList[p].mValueList[t]->mValueList,
                                    coordinates);
          prevLocalTime = lt;
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

namespace
{
// The state shared by the helpers of GridInterface::exteractQueryResult
struct ResultContext
{
  QueryServer::Query& gridQuery;
  const State& state;
  Query& masterquery;
  const Fmi::TimeZonePtr& tz;
  const Spine::TaggedLocation& tloc;
  const Spine::LocationPtr& loc;
  const std::string& country;
  int levelId;
  double& level;
  const T::Coordinate_vec& coordinates;
  AdditionalParameters& additionalParameters;
  std::map<UInt64, uint>& pidList;
  ContentServer::ServiceInterface& contentServer;
  Engine::Grid::Engine& gridEngine;
  const Fmi::TimeZones& timezones;
  int pLen;
  const TS::Value& missing_value;
};

// The values the query returned for parameter pid (or its alternative ai):
// single-column values into tsForParameter, multi-column or aggregated ones
// into tsForGroup
// Report a value list shorter than the list of timesteps
[[noreturn]] void throwNotEnoughTimesteps(const std::string& param, int t, int rLen, int tLen)
{
  Fmi::Exception exception(BCP, "Not enough timesteps!");
  exception.addParameter("Parameter", param);
  exception.addParameter("t", std::to_string(t));
  exception.addParameter("rLen", std::to_string(rLen));
  exception.addParameter("tLen", std::to_string(tLen));
  exception.addDetail(
      "A possible reason: grid-engine and timeseries aggregation used at the same "
      "time.");
  throw exception;
}

// The value record of column col at timestep t: the primary parameter's, or
// the alternative parameter's when the primary one has no value. Records the
// parameter used for the timestep in ctx.pidList.
const T::GridValue* selectRecord(
    const ResultContext& ctx, int pp, int pid, int ai, int pIdx, int col, int t)
{
  auto* rec = ctx.gridQuery.mQueryParameterList[pid].getValueListRecord(col, t);
  if (rec && (ai == 0 || rec->mValue != ParamValueMissing || !rec->mValueString.empty()))
  {
    ctx.pidList.insert(std::pair<UInt64, uint>(((UInt64)pIdx << 32) + t, pp));
  }
  else if (ai > 0)
  {
    rec = ctx.gridQuery.mQueryParameterList[ai].getValueListRecord(col, t);
    if (rec)
      ctx.pidList.insert(std::pair<UInt64, uint>(((UInt64)pIdx << 32) + t, ai));
  }
  return rec;
}

// The string or numeric value of a record, or the missing value
TS::Value recordValue(const T::GridValue* rec, const TS::Value& missing_value)
{
  if (rec && (rec->mValue != ParamValueMissing || !rec->mValueString.empty()))
  {
    if (!rec->mValueString.empty())
      return TS::Value(rec->mValueString);  // The parameter value is a string
    return TS::Value(rec->mValue);          // The parameter value is numeric
  }
  return missing_value;  // The parameter value is missing
}

void collectParameterValues(const ResultContext& ctx,
                            int pp,
                            int pid,
                            int ai,
                            int pIdx,
                            int columns,
                            int rLen,
                            int tLen,
                            bool funct,
                            TS::TimeSeries& tsForParameter,
                            TS::TimeSeriesGroup& tsForGroup)
{
  for (int col = 0; col < columns; col++)
  {
    TS::TimeSeries ts;

    for (int t = 0; t < tLen; t++)
    {
      if (t > rLen)
        throwNotEnoughTimesteps(ctx.gridQuery.mQueryParameterList[pid].mParam, t, rLen, tLen);

      auto dt = Fmi::date_time::from_time_t(
          ctx.gridQuery.mQueryParameterList[pid].mValueList[t]->mForecastTimeUTC);
      Fmi::LocalDateTime queryTime(dt, ctx.tz);

      const T::GridValue* rec = selectRecord(ctx, pp, pid, ai, pIdx, col, t);
      TS::TimedValue tsValue(queryTime, recordValue(rec, ctx.missing_value));
      if (columns == 1 && !funct)
      {
        // The parameter has only single value in the timestep
        tsForParameter.emplace_back(tsValue);
      }
      else
      {
        // The parameter has multiple values in the same timestep
        ts.emplace_back(tsValue);
      }
    }

    if (columns > 1 || funct)
    {
      T::GridValue val;
      if (ctx.gridQuery.mQueryParameterList[pid].mValueList[0]->mValueList.getGridValueByIndex(
              col, val))
      {
        TS::LonLatTimeSeries llSeries(TS::LonLat(val.mX, val.mY), ts);
        tsForGroup.emplace_back(llSeries);
      }
      else
      {
        TS::LonLatTimeSeries llSeries(TS::LonLat(0, 0), ts);
        tsForGroup.emplace_back(llSeries);
      }
    }
  }
}

// Time series of the requested coordinate parameter (lat, lon, latlon, ...)
// for every query coordinate. False if the parameter is not a coordinate.
bool coordinateParameterSeries(const ResultContext& ctx,
                               int pid,
                               int tLen,
                               TS::TimeSeriesGroup& tsForGroup)
{
  const char* cname[] = {
      "lat", "latitude", "lon", "longitude", "latlon", "lonlat", nullptr};
  uint aaa = 0;
  while (cname[aaa] != nullptr &&
         strcasecmp(ctx.gridQuery.mQueryParameterList[pid].mParam.c_str(), cname[aaa]) != 0)
    aaa++;

  if (cname[aaa] == nullptr)
    return false;

  // ################################################################################
  // # The requested parameter is a latlon coordinate or a part of it.
  // ################################################################################
  {

    int len = ctx.coordinates.size();
    for (int i = 0; i < len; i++)
    {
      TS::TimeSeries ts;
      for (int t = 0; t < tLen; t++)
      {
        auto dt = Fmi::date_time::from_time_t(
            ctx.gridQuery.mQueryParameterList[pid].mValueList[t]->mForecastTimeUTC);
        Fmi::LocalDateTime queryTime(dt, ctx.tz);

        switch (aaa)
        {
          case 0:  // lat
          case 1:  // latitude
          {
            TS::TimedValue tsValue(queryTime, TS::Value(ctx.coordinates[i].y()));
            ts.emplace_back(tsValue);
          }
          break;

          case 2:  // lon
          case 3:  // longitude
          {
            TS::TimedValue tsValue(queryTime, TS::Value(ctx.coordinates[i].x()));
            ts.emplace_back(tsValue);
          }
          break;
          case 4:  // latlon
          {
            TS::TimedValue tsValue(queryTime,
                                   TS::LonLat(ctx.coordinates[i].y(), ctx.coordinates[i].x()));
            ts.emplace_back(tsValue);
          }
          break;
          case 5:  // lonlat
          {
            TS::TimedValue tsValue(queryTime,
                                   TS::LonLat(ctx.coordinates[i].x(), ctx.coordinates[i].y()));
            ts.emplace_back(tsValue);
          }
          break;
          default:
            break;
        }
      }
      TS::LonLatTimeSeries llSeries(TS::LonLat(0, 0), ts);
      tsForGroup.emplace_back(llSeries);
    }
  }
  return true;

}

// The value of a parameter which is not a data parameter at timestep t
// The arguments of the helpers of nonGridParameterValue
struct NonGridArgs
{
  int pid;
  int t;
  time_t ft;
  int rLen;
  int tLen;
  const Fmi::LocalDateTime& queryTime;
  TS::TimeSeries& tsForParameter;
  TS::TimeSeries& tsForNonGridParam;
};

// The requested parameter is Y-coordinate in the given CRS
void yCoordinateValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is Y-coordinate in the given CRS.
  // ################################################################################

  int len = ctx.coordinates.size();
  std::ostringstream output;
  if (ctx.coordinates.size() > 1)
    output << "[";

  if (ctx.masterquery.crs.empty() || ctx.masterquery.crs == "EPSG:4326")
  {
    for (int i = 0; i < len; i++)
    {
      output << ctx.masterquery.valueformatter.format(
          ctx.coordinates[i].y(), ctx.gridQuery.mQueryParameterList[a.pid].mPrecision);
      if ((i + 1) < len)
        output << " ";
    }
  }
  else
  {
    Fmi::CoordinateTransformation transformation("WGS84", ctx.masterquery.crs);

    for (int i = 0; i < len; i++)
    {
      double lon = ctx.coordinates[i].x();
      double lat = ctx.coordinates[i].y();
      transformation.transform(lon, lat);

      output << ctx.masterquery.valueformatter.format(
          lat, ctx.gridQuery.mQueryParameterList[a.pid].mPrecision);
      if ((i + 1) < len)
        output << " ";
    }
  }

  if (ctx.coordinates.size() > 1)
    output << "]";

  TS::TimedValue tsValue(a.queryTime, TS::Value(output.str()));
  a.tsForNonGridParam.emplace_back(tsValue);
}

// The requested parameter is X-coordinate in the given CRS
void xCoordinateValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is X-coordinate in the given CRS.
  // ################################################################################

  int len = ctx.coordinates.size();
  std::ostringstream output;
  if (ctx.coordinates.size() > 1)
    output << "[";

  if (ctx.masterquery.crs.empty() || ctx.masterquery.crs == "EPSG:4326")
  {
    for (int i = 0; i < len; i++)
    {
      output << ctx.masterquery.valueformatter.format(
          ctx.coordinates[i].x(), ctx.gridQuery.mQueryParameterList[a.pid].mPrecision);
      if ((i + 1) < len)
        output << " ";
    }
  }
  else
  {
    Fmi::CoordinateTransformation transformation("WGS84", ctx.masterquery.crs);

    for (int i = 0; i < len; i++)
    {
      double lon = ctx.coordinates[i].x();
      double lat = ctx.coordinates[i].y();
      transformation.transform(lon, lat);

      output << ctx.masterquery.valueformatter.format(
          lon, ctx.gridQuery.mQueryParameterList[a.pid].mPrecision);
      if ((i + 1) < len)
        output << " ";
    }
  }

  if (ctx.coordinates.size() > 1)
    output << "]";

  TS::TimedValue tsValue(a.queryTime, TS::Value(output.str()));
  a.tsForNonGridParam.emplace_back(tsValue);
}

// The value of a special (time or location) parameter
void specialParameterValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is a special parameter.
  // ################################################################################

  // These parameters might be partly same that is checked in the next two conditions.

  auto paramname = ctx.gridQuery.mQueryParameterList[a.pid].mParam;
  auto timezone = ctx.masterquery.timezone;
  if (timezone == LOCALTIME_PARAM)
    timezone = ctx.loc->timezone;

  if (TS::is_time_parameter(paramname))
  {
    TS::Value pValue = TS::time_parameter(paramname,
                                          a.queryTime,
                                          ctx.state.getTime(),
                                          *ctx.loc,
                                          timezone,
                                          ctx.timezones,
                                          ctx.masterquery.outlocale,
                                          *ctx.masterquery.timeformatter,
                                          ctx.masterquery.timestring);

    TS::TimedValue tsValue(a.queryTime, pValue);
    a.tsForNonGridParam.emplace_back(tsValue);
  }
  else if (TS::is_location_parameter(ctx.gridQuery.mQueryParameterList[a.pid].mParam))
  {
    TS::Value pValue =
        TS::location_parameter(ctx.loc,
                               paramname,
                               ctx.masterquery.valueformatter,
                               timezone,
                               ctx.gridQuery.mQueryParameterList[a.pid].mPrecision,
                               ctx.masterquery.crs);
    TS::TimedValue tsValue(a.queryTime, pValue);
    a.tsForNonGridParam.emplace_back(tsValue);
  }
}

// A detail of a result parameter, requested as @<detailId>-<paramIndex>
// The detail n of result parameter i at timestep t (see parameterDetailValue)
TS::Value parameterDetail(
    const ResultContext& ctx, int t, const std::string& n, uint i, const std::string& producerName)
{
  if (n == "I")
  {
    auto tmp = fmt::format(
        "{}:{}:{}:{}:{}:{}:{}",
        ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mParameterKey,
        producerName,
        ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mGeometryId,
        C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mParameterLevelId),
        C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mParameterLevel),
        C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mForecastType),
        C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mForecastNumber));
    return tmp;
  }
  else if (n == "P")  // Produceer
  {
    return producerName;
  }
  else if (n == "F")  // File
  {
    std::string fileName;
    T::FileInfo fInfo;
    const auto fileId = ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mFileId[0];
    if (ctx.contentServer.getFileInfoById(0, fileId, fInfo) == 0)
      fileName = fInfo.mName;

    return fileName;
  }
  else if (n == "G")  // Generation
  {
    T::GenerationInfo info;
    if (ctx.gridEngine.getGenerationInfoById(
            C_INT64(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mGenerationId),
            info))
    {
      return info.mName;
    }
    else
    {
      return C_INT64(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mGenerationId);
    }
  }
  else if (n == "GM")  // Geometry
  {
    return C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mGeometryId);
  }
  else if (n == "LT")  // Level type
  {
    return C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mParameterLevelId);
  }
  else if (n == "L")  // Level
  {
    return C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mParameterLevel);
  }
  else if (n == "FT")  // Forecast type
  {
    return C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mForecastType);
  }
  else if (n == "FN")  // Forecast number
  {
    return C_INT(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mForecastNumber);
  }
  else if (n == "AT")  // Analysis time / origintime
  {
    return ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mAnalysisTime;
  }
  else if (n == "LON" || n == "LAT" || n == "LATLON" || n == "LONLAT")
  {
    return format_coordinates(ctx.gridQuery.mQueryParameterList[i].mValueList[t]->mValueList,
                              ctx.masterquery.valueformatter,
                              n);
  }
  else
  {
    return ctx.missing_value;
  }
}

void parameterDetailValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # Details related to a requested parameter (identified by index number)
  // ################################################################################

  // When the caller want to get more details about a result parameter, he/she can
  // request that by using syntax: '@' <detailId>-<paramIndex>. For example:
  //
  //    @P-0    => The producer name of the first parameter in the result (index starts
  //    from zero).
  //    @P-1    => The producer name of the second parameter in the result.
  //    @I-3    => The complete parameter identifier (for example: T-K:ECG:1093:6:2:3:7)

  std::string n;
  int idx = -1;

  const std::string& pstr = ctx.gridQuery.mQueryParameterList[a.pid].mParam;
  const auto dash = pstr.find('-');
  if (dash != std::string::npos)
  {
    n = pstr.substr(1, dash - 1);
    idx = Fmi::stoi_opt(pstr.substr(dash + 1)).value_or(-1);
  }

  if (idx >= 0 && idx < ctx.pLen)
  {
    auto cpid = ctx.pidList.find(((UInt64)(idx) << 32) + a.t);
    if (cpid != ctx.pidList.end())
    {
      uint i = cpid->second;
      std::string producerName;
      T::ProducerInfo producer;
      if (ctx.gridEngine.getProducerInfoById(
              ctx.gridQuery.mQueryParameterList[i].mValueList[a.t]->mProducerId, producer))
        producerName = producer.mName;

      TS::TimedValue tsValue(a.queryTime, parameterDetail(ctx, a.t, n, i, producerName));
      a.tsForNonGridParam.emplace_back(tsValue);
    }
    else
    {
      TS::TimedValue tsValue(a.queryTime, ctx.missing_value);
      a.tsForNonGridParam.emplace_back(tsValue);
    }
  }
  else
  {
    // No such parameter: the column must still exist, or the later columns would shift
    TS::TimedValue tsValue(a.queryTime, ctx.missing_value);
    a.tsForNonGridParam.emplace_back(tsValue);
  }
}

// The level of the parameters
void parameterLevelValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is the parameter level.
  // ################################################################################

  // This parameter was used earlier, but it is not very informative anymore, because
  // each parameter can have different level.

  int idx = 0;
  int levelValue = ctx.level;
  if (levelValue > 0  &&  ctx.levelId == 2)
    levelValue = ctx.level / 100;

  while (idx < ctx.pLen && levelValue <= 0)
  {
    if (ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mParameterLevel > 0)
    {
      levelValue = ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mParameterLevel;
      if (levelValue < 0)
        ctx.level = 0;

      if (ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mParameterLevelId == 2)
        levelValue = levelValue / 100;
    }
    idx++;
  }
  levelValue = std::max(levelValue, 0);

  TS::TimedValue tsValue(a.queryTime, levelValue);
  a.tsForNonGridParam.emplace_back(tsValue);
}

// The producer of the parameters
void producerValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is the parameter model/producer
  // ################################################################################

  // This parameter was used earlier, but it is not very informative anymore, because
  // each parameter can have different model/producer.

  int idx = 0;
  while (idx < ctx.pLen)
  {
    if (ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mProducerId > 0)
    {
      T::ProducerInfo producer;
      if (ctx.gridEngine.getProducerInfoById(
              ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mProducerId, producer))
      {
        TS::TimedValue tsValue(a.queryTime, producer.mName);
        a.tsForNonGridParam.emplace_back(tsValue);
        idx = ctx.pLen + 10;
      }
    }
    idx++;
  }

  if (idx == ctx.pLen)
  {
    std::string producer = "Unknown";
    if (ctx.gridQuery.mProducerNameList.size() == 1)
    {
      std::vector<std::string> pnameList;
      ctx.gridEngine.getProducerNameList(ctx.gridQuery.mProducerNameList[0], pnameList);
      if (!pnameList.empty())
        producer = pnameList[0];
    }

    TS::TimedValue tsValue(a.queryTime, producer);
    a.tsForNonGridParam.emplace_back(tsValue);
  }
}

// The analysis time of the parameters
void originTimeValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is the parameter origintime / analysis time.
  // ################################################################################

  // This parameter was used earlier, but it is not very informative anymore, because
  // each parameter can have different origintime/analysis time.

  int idx = 0;
  while (idx < ctx.pLen)
  {
    if (ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mGenerationId > 0)
    {
      T::GenerationInfo info;
      bool res = ctx.gridEngine.getGenerationInfoById(
          ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mGenerationId, info);
      if (res)
      {
        Fmi::LocalDateTime origTime(toTimeStamp(info.mAnalysisTime), ctx.tz);
        TS::TimedValue tsValue(a.queryTime, ctx.masterquery.timeformatter->format(origTime));
        a.tsForNonGridParam.emplace_back(tsValue);
        idx = ctx.pLen + 10;
      }
    }
    idx++;
  }
  if (idx == ctx.pLen)
  {
    TS::TimedValue tsValue(a.queryTime, std::string("Unknown"));
    a.tsForNonGridParam.emplace_back(tsValue);
  }
}

// The modification time of the parameters
void modificationTimeValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is the parameter modification time.
  // ################################################################################

  // This parameter was used earlier, but it is not very informative anymore, because
  // each parameter can have different modification time.

  int idx = 0;
  while (idx < ctx.pLen)
  {
    if (ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mModificationTime > 0)
    {
      auto utcT = Fmi::date_time::from_time_t(
          ctx.gridQuery.mQueryParameterList[idx].mValueList[a.t]->mModificationTime);
      Fmi::LocalDateTime modTime(utcT, ctx.tz);
      TS::TimedValue tsValue(a.queryTime, ctx.masterquery.timeformatter->format(modTime));
      a.tsForNonGridParam.emplace_back(tsValue);
      idx = ctx.pLen + 10;
    }
    idx++;
  }

  if (idx == ctx.pLen)
  {
    TS::TimedValue tsValue(a.queryTime, std::string("Unknown"));
    a.tsForNonGridParam.emplace_back(tsValue);
  }
}

// The identification of a parameter of an INFO request
void parameterInfoValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // ################################################################################
  // # The requested parameter is not expected to return any values.
  // ################################################################################

  // When the request format is "INFO", no data is fetched. However, it shows the exact
  // identification of the parameters that would be fetched in a normal request. This
  // feature can be used in order to check that data comes from expected producers,
  // generations, geometeries, level types and levels.

  std::string producerName;
  T::ProducerInfo producer;
  if (ctx.gridEngine.getProducerInfoById(
          ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mProducerId, producer))
    producerName = producer.mName;

  auto tmp = fmt::format(
      "{}:{}:{}:{}:{}:{}:{} {} flags:{}",
      ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mParameterKey,
      producerName,
      ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mGeometryId,
      C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mParameterLevelId),
      C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mParameterLevel),
      C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mForecastType),
      C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mForecastNumber),
      ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mAnalysisTime,
      C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[a.t]->mFlags));

  TS::TimedValue tsValue(a.queryTime, std::string(tmp));
  a.tsForParameter.emplace_back(tsValue);
}

// The identifications of the parameters matching an ambiguous definition
void multiMatchValue(const ResultContext& ctx, const NonGridArgs& a)
{
  // It seems that there are more values available for each time step than
  // expected. This usually happens if the requested parameter definition does not
  // contain enough information in order to identify an unique parameter. For
  // example, if the parameter definition does not contain level information then
  // the result is that we get values from several levels.

  std::set<std::string> pList;

  for (int r = 0; r < a.rLen; r++)
  {
    if (ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mForecastTimeUTC == a.ft)
    {
      std::string producerName;
      T::ProducerInfo producer;
      if (ctx.gridEngine.getProducerInfoById(
              ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mProducerId, producer))
        producerName = producer.mName;

      std::string tmp = fmt::format(
          "{}:{}:{}:{}:{}:{}",
          ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mParameterKey,
          C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mParameterLevelId),
          C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mParameterLevel),
          C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mForecastType),
          C_INT(ctx.gridQuery.mQueryParameterList[a.pid].mValueList[r]->mForecastNumber),
          producerName);

      if (pList.find(tmp) == pList.end())
        pList.insert(tmp);
    }
  }

  std::string tmp = "### MULTI-MATCH ### ";
  for (const auto& p : pList)
  {
    tmp += p;
    tmp += ' ';
  }

  TS::TimedValue tsValue(a.queryTime, tmp);
  a.tsForNonGridParam.emplace_back(tsValue);
}

void nonGridParameterValue(const ResultContext& ctx,
                           int pid,
                           int t,
                           time_t ft,
                           int rLen,
                           int tLen,
                           const Fmi::LocalDateTime& queryTime,
                           std::string& paramValue,
                           TS::TimeSeries& tsForParameter,
                           TS::TimeSeries& tsForNonGridParam)
{
  const NonGridArgs a{pid, t, ft, rLen, tLen, queryTime, tsForParameter, tsForNonGridParam};
  if ((ctx.gridQuery.mQueryParameterList[pid].mFlags &
       QueryServer::QueryParameter::Flags::InvisibleParameter) != 0)
  {
    // ################################################################################
    // # This is invisible parameter. We should do nothing to it.
    // ################################################################################
  }
  else if (strcasecmp(ctx.gridQuery.mQueryParameterList[pid].mParam.c_str(), "y") == 0)
  {
    yCoordinateValue(ctx, a);
  }
  else if (strcasecmp(ctx.gridQuery.mQueryParameterList[pid].mParam.c_str(), "x") == 0)
  {
    xCoordinateValue(ctx, a);
  }
  else if (UtilityFunctions::is_special_parameter(
               ctx.gridQuery.mQueryParameterList[pid].mParam))
  {
    specialParameterValue(ctx, a);
  }
  else if (ctx.additionalParameters.getParameterValueByLocation(
               ctx.gridQuery.mQueryParameterList[pid].mParam,
               ctx.tloc.tag,
               ctx.loc,
               ctx.country,
               ctx.gridQuery.mQueryParameterList[pid].mPrecision,
               paramValue))
  {
    // ################################################################################
    // # The requested parameter is counted according to the given location.
    // ################################################################################

    TS::TimedValue tsValue(queryTime, paramValue);
    tsForNonGridParam.emplace_back(tsValue);
  }
  else if (ctx.additionalParameters.getParameterValueByLocationAndTime(
               ctx.gridQuery.mQueryParameterList[pid].mParam,
               ctx.tloc.tag,
               ctx.loc,
               queryTime,
               ctx.tz,
               ctx.gridQuery.mQueryParameterList[pid].mPrecision,
               paramValue))
  {
    // ################################################################################
    // # The requested parameter is counted according to the given location and time.
    // ################################################################################

    TS::TimedValue tsValue(queryTime, paramValue);
    tsForNonGridParam.emplace_back(tsValue);
  }
  else if (ctx.gridQuery.mQueryParameterList[pid].mParam.substr(0, 1) == "@")
  {
    parameterDetailValue(ctx, a);
  }
  else if (ctx.gridQuery.mQueryParameterList[pid].mParam == "level")
  {
    parameterLevelValue(ctx, a);
  }
  else if (ctx.gridQuery.mQueryParameterList[pid].mParam == "model" ||
           ctx.gridQuery.mQueryParameterList[pid].mParam == "producer")
  {
    producerValue(ctx, a);
  }
  else if (ctx.gridQuery.mQueryParameterList[pid].mParam == "origintime")
  {
    originTimeValue(ctx, a);
  }
  else if (ctx.gridQuery.mQueryParameterList[pid].mParam == "modtime" ||
           ctx.gridQuery.mQueryParameterList[pid].mParam == "mtime")
  {
    modificationTimeValue(ctx, a);
  }
  else if ((ctx.gridQuery.mQueryParameterList[pid].mFlags &
            QueryServer::QueryParameter::Flags::NoReturnValues) != 0 &&
           (ctx.gridQuery.mQueryParameterList[pid].mValueList[t]->mFlags &
            QueryServer::ParameterValues::Flags::DataAvailable) != 0)
  {
    parameterInfoValue(ctx, a);
  }
  else if (rLen > tLen)
  {
    multiMatchValue(ctx, a);
  }
  else
  {
    TS::TimedValue tsValue(queryTime, ctx.missing_value);
    tsForParameter.emplace_back(tsValue);
  }
}

// The values of a parameter which is not a data parameter at every timestep
void nonGridParameterSeries(const ResultContext& ctx,
                            int pid,
                            int rLen,
                            TS::TimeSeries& tsForParameter,
                            TS::TimeSeries& tsForNonGridParam)
{
  std::string paramValue;
  int tLen = ctx.gridQuery.mForecastTimeList.size();
  int t = 0;

  for (auto ft = ctx.gridQuery.mForecastTimeList.begin(); ft != ctx.gridQuery.mForecastTimeList.end();
       ++ft)
  {
    auto dt = Fmi::date_time::from_time_t(*ft);
    Fmi::LocalDateTime queryTime(dt, ctx.tz);
    nonGridParameterValue(
        ctx, pid, t, *ft, rLen, tLen, queryTime, paramValue, tsForParameter, tsForNonGridParam);
    t++;
  }
}

// Aggregate a non-empty time series and add it to the result data
void appendAggregated(std::vector<TS::TimeSeriesData>& aggregatedData,
                      const TS::TimeSeriesPtr& ts,
                      const TS::DataFunctions& functions,
                      std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  if (ts->empty())
    return;
  TS::TimeSeriesPtr aggregatedTs = TS::aggregate(ts, functions, ts->getTimes());
  aggregatedTs = erase_redundant_timesteps(aggregatedTs, aggregationTimes);
  aggregatedData.emplace_back(aggregatedTs);
}

// Aggregate a non-empty time series group and add it to the result data
void appendAggregated(std::vector<TS::TimeSeriesData>& aggregatedData,
                      const TS::TimeSeriesGroupPtr& tsg,
                      const TS::DataFunctions& functions,
                      std::set<Fmi::LocalDateTime>& aggregationTimes)
{
  if (tsg->empty())
    return;
  TS::TimeSeriesGroupPtr aggregatedTsg = TS::aggregate(tsg, functions, tsg->front().getTimes());
  aggregatedTsg = erase_redundant_timesteps(aggregatedTsg, aggregationTimes);
  aggregatedData.emplace_back(aggregatedTsg);
}


// Number of value columns the query returned for parameter pp (0 if none)
int valueColumns(QueryServer::Query& gridQuery, int pp, int& columns)
{
  int rows = 0;
  if (C_INT(gridQuery.mQueryParameterList.size()) > pp &&
      !gridQuery.mQueryParameterList[pp].mValueList.empty())
    gridQuery.mQueryParameterList[pp].getValueListSize(columns, rows);
  return columns;
}
}  // namespace

void GridInterface::exteractQueryResult(const std::shared_ptr<QueryServer::Query>& gridQuery,
                                        const State& state,
                                        Query& masterquery,
                                        TS::OutputData& outputData,
                                        const QueryServer::QueryStreamer_sptr& /*queryStreamer*/,
                                        const AreaProducers& /*areaproducers*/,
                                        const Fmi::TimeZonePtr& tz,
                                        const Spine::TaggedLocation& tloc,
                                        const Spine::LocationPtr& loc,
                                        const std::string& country,
                                        int levelId,
                                        double level)
{
  FUNCTION_TRACE
  try
  {
    std::shared_ptr<ContentServer::ServiceInterface> contentServer =
        itsGridEngine->getContentServer_sptr();

    TS::Value missing_value = TS::None();
    AdditionalParameters additionalParameters(itsTimezones,
                                              masterquery.outlocale,
                                              *masterquery.timeformatter,
                                              masterquery.valueformatter);

    const TS::OptionParsers::ParameterFunctionList& paramFuncs =
        masterquery.poptions.parameterFunctions();

    T::Coordinate_vec coordinates;
    std::set<Fmi::LocalDateTime> aggregationTimes;
    exteractCoordinatesAndAggrecationTimes(gridQuery, tz, coordinates, aggregationTimes);

    // Going through all parameters

    std::map<UInt64, uint> pidList;

    int pIdx = 0;
    int pLen = C_INT(gridQuery->mQueryParameterList.size());
    const ResultContext ctx{*gridQuery,
                            state,
                            masterquery,
                            tz,
                            tloc,
                            loc,
                            country,
                            levelId,
                            level,
                            coordinates,
                            additionalParameters,
                            pidList,
                            *contentServer,
                            *itsGridEngine,
                            itsTimezones,
                            pLen,
                            missing_value};
    for (int pp = 0; pp < pLen; pp++)
    {
      int pid = pp;
      int ai = gridQuery->mQueryParameterList[pp].mAlternativeParamId;

      if ((gridQuery->mQueryParameterList[pp].mFlags &
           QueryServer::QueryParameter::Flags::AlternativeParameter) == 0)
      {
        Fmi::check_cancelled();

        std::vector<TS::TimeSeriesData> aggregatedData;

        TS::TimeSeriesPtr tsForParameter(new TS::TimeSeries);
        TS::TimeSeriesPtr tsForNonGridParam(new TS::TimeSeries);
        TS::TimeSeriesGroupPtr tsForGroup(new TS::TimeSeriesGroup());

        // Use the alternative parameter if the primary one returned no values
        int columns = 0;
        if (valueColumns(*gridQuery, pp, columns) == 0 && ai > 0)
        {
          pid = ai;
          pidList[pIdx] = ai;
          int rows = 0;
          gridQuery->mQueryParameterList[pid].getValueListSize(columns, rows);
        }

        int rLen = gridQuery->mQueryParameterList[pid].mValueList.size();
        int tLen = gridQuery->mForecastTimeList.size();
        bool processed = false;

        bool funct = false;
        if (gridQuery->mQueryParameterList[pid].mFlags & TimeseriesFunctionFlag)
          funct = true;

        if (columns > 0 && rLen <= tLen)
        {
          processed = true;
          // The query has returned at least some values for the parameter.

          collectParameterValues(
              ctx, pp, pid, ai, pIdx, columns, rLen, tLen, funct, *tsForParameter, *tsForGroup);
        }

        // If "processed" variable is false then the query has returned no values for the parameter.
        // This usually means that the parameter is not a data parameter. It is most likely "a
        // special parameter" that is based on the given query location, time, level, etc.

        if (!processed && coordinates.size() > 1)
          processed = coordinateParameterSeries(ctx, pid, tLen, *tsForGroup);

        if (!processed)
        {
          nonGridParameterSeries(ctx, pid, rLen, *tsForParameter, *tsForNonGridParam);
          appendAggregated(aggregatedData, tsForNonGridParam, paramFuncs[pIdx].functions, aggregationTimes);
        }

        appendAggregated(aggregatedData, tsForParameter, paramFuncs[pIdx].functions, aggregationTimes);
        appendAggregated(aggregatedData, tsForGroup, paramFuncs[pIdx].functions, aggregationTimes);

        PostProcessing::store_data(aggregatedData, masterquery, outputData);
        pIdx++;
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

void GridInterface::processGridQuery(const State& state,
                                     Query& masterquery,
                                     TS::OutputData& outputData,
                                     const QueryServer::QueryStreamer_sptr& queryStreamer,
                                     const AreaProducers& areaproducers,
                                     const ProducerDataPeriod& /* producerDataPeriod */,
                                     const Spine::TaggedLocation& tloc,
                                     const Spine::LocationPtr& loc,
                                     const std::string& country,
                                     const T::GeometryId_set& geometryIdList,
                                     const std::vector<std::vector<T::Coordinate>>& polygonPath)
{
  FUNCTION_TRACE
  try
  {
    TS::Value missing_value = TS::None();

    auto latestTimestep = masterquery.latestTimestep;

    std::string timezoneName = loc->timezone;
    Fmi::TimeZonePtr localtz = itsTimezones.time_zone_from_string(loc->timezone);
    Fmi::TimeZonePtr tz = localtz;

    if (masterquery.timezone != "localtime")
    {
      timezoneName = masterquery.timezone;
      tz = itsTimezones.time_zone_from_string(timezoneName);
    }

    int qLevelId = -1;
    std::string geometryIdStr;

    findLevelId(masterquery, areaproducers, qLevelId, geometryIdStr);

    for (uint mode = 0; mode < 3; mode++)
    {
      std::vector<double> levels;
      findLevels(masterquery, areaproducers, mode, qLevelId, levels);

      // Requesting data level by level.

      for (const auto level : levels)
      {
        masterquery.latestTimestep = latestTimestep;

        std::shared_ptr<QueryServer::Query> originalGridQuery(new QueryServer::Query());

        if (geometryIdStr > "")
        {
          // The producer's alias definition is forcing the query to use a certain geometry.
          splitString(geometryIdStr, ',', originalGridQuery->mGeometryIdList);
        }

        // Preparing the Query object.
        prepareGridQuery(*originalGridQuery,
                         masterquery,
                         mode,
                         qLevelId,
                         level,
                         areaproducers,
                         tloc,
                         loc,
                         geometryIdList,
                         polygonPath);

        std::vector<TS::TimeSeriesData> tsdatavector;
        outputData.emplace_back(make_pair(get_location_id(tloc.loc), tsdatavector));

        if (queryStreamer != nullptr)
        {
          originalGridQuery->mFlags |= QueryServer::Query::Flags::GeometryHitNotRequired;
        }

        // Executing the query. The reqsult query object is returned as a shared pointer to a
        // Query-object. This object can point to the original query-object as well as a cached
        // query-object.

        Fmi::check_cancelled();

        std::shared_ptr<QueryServer::Query> gridQuery =
            itsGridEngine->executeQuery(originalGridQuery);

        check_result_limits(*gridQuery, outputData, itsRequestLimits);

        if (queryStreamer != nullptr)
        {
          queryStreamer->init(0, itsGridEngine->getQueryServer_sptr());
          insertFileQueries(*gridQuery, queryStreamer);
        }

        exteractQueryResult(gridQuery,
                            state,
                            masterquery,
                            outputData,
                            queryStreamer,
                            areaproducers,
                            tz,
                            tloc,
                            loc,
                            country,
                            qLevelId,
                            level);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

}  // namespace TimeSeries
}  // namespace Plugin
}  // namespace SmartMet

// ======================================================================
