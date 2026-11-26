// ======================================================================
/*!
 * \brief Utility functions for parsing the request
 */
// ======================================================================

#include "Query.h"
#include "Config.h"
#include "Precision.h"
#include "State.h"
#include <boost/algorithm/string.hpp>
#include <engines/geonames/Engine.h>
#include <engines/grid/Engine.h>
#include <engines/observation/ExternalAndMobileProducerId.h>
#include <engines/querydata/Engine.h>
#include <gis/CoordinateTransformation.h>
#include <gis/SpatialReference.h>
#include <grid-content/queryServer/definition/AliasFileCollection.h>
#include <grid-files/common/Attribute.h>
#include <grid-files/common/GeneralFunctions.h>
#include <grid-files/common/Typedefs.h>
#include <locus/QueryOptions.h>
#include <macgyver/AnsiEscapeCodes.h>
#include <macgyver/DistanceParser.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TimeFormatter.h>
#include <macgyver/TimeParser.h>
#include <macgyver/TimeZones.h>
#include <newbase/NFmiGlobals.h>
#include <spine/Convenience.h>
#include <spine/HTTP.h>
#include <spine/Parameter.h>
#include <timeseries/DataFunction.h>
#include <timeseries/ParameterFactory.h>
#include <timeseries/RequestLimits.h>
#include <algorithm>
#include <ctime>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <utility>

using namespace std;

namespace SmartMet
{
namespace Plugin
{
namespace TimeSeries
{
namespace
{
const char* default_timezone = "localtime";
}  // namespace

namespace
{
void set_max_agg_interval_behind(const TS::DataFunction& func, unsigned int& max_interval)
{
  try
  {
    if (func.type() == TS::FunctionType::TimeFunction)
    {
      max_interval = std::max(max_interval, func.getAggregationIntervalBehind());
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void set_max_agg_interval_ahead(const TS::DataFunction& func, unsigned int& max_interval)
{
  try
  {
    if (func.type() == TS::FunctionType::TimeFunction)
    {
      max_interval = std::max(max_interval, func.getAggregationIntervalAhead());
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void set_agg_interval_behind(TS::DataFunction& func, unsigned int interval)
{
  try
  {
    if (func.getAggregationIntervalBehind() == std::numeric_limits<unsigned int>::max())
      func.setAggregationIntervalBehind(interval);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void set_agg_interval_ahead(TS::DataFunction& func, unsigned int interval)
{
  try
  {
    if (func.getAggregationIntervalAhead() == std::numeric_limits<unsigned int>::max())
      func.setAggregationIntervalAhead(interval);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void report_unsupported_option(const std::string& name, const std::optional<std::string>& value)
{
  if (value)
    std::cerr << (Spine::log_time_str() + ANSI_FG_RED + " [timeseries] Deprecated option '" + name +
                  ANSI_FG_DEFAULT)
              << std::endl;
}

Fmi::ValueFormatterParam valueformatter_params(const Spine::HTTP::Request& req)
{
  Fmi::ValueFormatterParam opt;
  opt.missingText = Spine::optional_string(req.getParameter("missingtext"), "nan");
  opt.floatField = Spine::optional_string(req.getParameter("floatfield"), "fixed");

  if (Spine::optional_string(req.getParameter("format"), "") == "wxml")
    opt.missingText = "NaN";
  return opt;
}

// ----------------------------------------------------------------------
/*!
 * \brief Estimate the number of times generated for the request without generating them
 *
 * Returns 0 if the count cannot be estimated: data times, an explicit timesteps= count
 * (checked separately) or times taken from the data. The estimate is an upper bound.
 */
// ----------------------------------------------------------------------

std::size_t estimate_time_count(const TS::TimeSeriesGeneratorOptions& toptions)
{
  if (toptions.timeSteps || toptions.startTimeData || toptions.endTimeData ||
      toptions.startTime.is_special() || toptions.endTime.is_special() ||
      toptions.endTime < toptions.startTime)
    return 0;

  std::size_t per_day = 0;  // times per day
  std::size_t total = 0;    // times ignoring the days filter

  if (toptions.mode == TS::TimeSeriesGeneratorOptions::TimeSteps)
  {
    // The generator uses a 60 minute timestep by default, 0 means just the start and end times
    const unsigned int timestep = (toptions.timeStep ? *toptions.timeStep : 60);
    if (timestep == 0)
      return 0;
    const auto span_minutes = (toptions.endTime - toptions.startTime).total_minutes();
    per_day = (24 * 60 + timestep - 1) / timestep;
    total = static_cast<std::size_t>(span_minutes / timestep) + 1;
  }
  else if (toptions.mode == TS::TimeSeriesGeneratorOptions::FixedTimes)
  {
    // Each day touched by the period may produce all the fixed times
    const auto ndays = (toptions.endTime.date() - toptions.startTime.date()) + 1;
    per_day = toptions.timeList.size();
    total = static_cast<std::size_t>(ndays) * per_day;
  }
  else
    return 0;

  // The days filter selects at most days.size() days in each month
  if (!toptions.days.empty())
  {
    const auto d1 = toptions.startTime.date();
    const auto d2 = toptions.endTime.date();
    const auto nmonths = (static_cast<long>(d2.year()) - static_cast<long>(d1.year())) * 12 +
                         static_cast<long>(d2.month()) - static_cast<long>(d1.month()) + 1;
    total = std::min(total, static_cast<std::size_t>(nmonths) * toptions.days.size() * per_day);
  }

  return total;
}

}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief The constructor parses the query string
 */
// ----------------------------------------------------------------------

Query::Query(const State& state, const Spine::HTTP::Request& req, Config& config)
    : ObsQueryParams(req),
      valueformatter(valueformatter_params(req)),
      timeAggregationRequested(false)
{
  try
  {
    report_unsupported_option("adjustfield", req.getParameter("adjustfield"));
    report_unsupported_option("width", req.getParameter("width"));
    report_unsupported_option("fill", req.getParameter("fill"));
    report_unsupported_option("showpos", req.getParameter("showpos"));
    report_unsupported_option("uppercase", req.getParameter("uppercase"));

    language = Spine::optional_string(req.getParameter("lang"), config.defaultLanguage());

    time_t tt = time(nullptr);
    if ((config.itsLastAliasCheck + 10) < tt)
    {
      config.itsAliasFileCollection.checkUpdates(false);
      config.itsLastAliasCheck = tt;
    }

    itsAliasFileCollectionPtr = &config.itsAliasFileCollection;

    forecastSource = Spine::optional_string(req.getParameter("source"), "");

    parse_attr(req);

    if (!parse_grib_loptions(state))
    {
      loptions = std::make_shared<Engine::Geonames::LocationOptions>(
          state.getGeoEngine().parseLocations(req));

      auto lon_coord = Spine::optional_double(req.getParameter("x"), kFloatMissing);
      auto lat_coord = Spine::optional_double(req.getParameter("y"), kFloatMissing);
      auto source_crs = Spine::optional_string(req.getParameter("crs"), "");

      if (lon_coord != kFloatMissing && lat_coord != kFloatMissing && !source_crs.empty())
      {
        // Transform lon_coord, lat_coord to lonlat parameter
        if (source_crs != "ESPG:4326")
        {
          Fmi::CoordinateTransformation transformation(source_crs, "WGS84");
          transformation.transform(lon_coord, lat_coord);
        }
        auto tmpReq = req;
        tmpReq.addParameter("lonlat",
                            (Fmi::to_string(lon_coord) + "," + Fmi::to_string(lat_coord)));
        loptions = std::make_shared<Engine::Geonames::LocationOptions>(
            state.getGeoEngine().parseLocations(tmpReq));
      }
    }

    // Store WKT-geometries
    wktGeometries = state.getGeoEngine().getWktGeometries(*loptions, language);

    toptions = TS::parseTimes(req);

#ifdef MYDEBUG
    std::cout << "Time options: " << std::endl << toptions << std::endl;
#endif

    latestTimestep = toptions.startTime;

    starttimeOptionGiven = (!!req.getParameter("starttime") || !!req.getParameter("now"));
    std::string endtime = Spine::optional_string(req.getParameter("endtime"), "");
    endtimeOptionGiven = (endtime != "now");

    // Security (C-6): reject absurd time-step requests before any time series is
    // generated, so a single request cannot materialize an unbounded list and
    // exhaust server memory.
    validate_time_options(config);

    debug = Spine::optional_bool(req.getParameter("debug"), false);

    timezone = Spine::optional_string(req.getParameter("tz"), default_timezone);
    if (timezone != default_timezone && !boost::iequals(timezone, "utc") &&
        !state.getTimeZones().is_region(timezone))
      throw Fmi::Exception(BCP, "Unknown time zone '" + timezone + "'").disableStackTrace();

    step = Spine::optional_double(req.getParameter("step"), 1.0);
    leveltype = Spine::optional_string(req.getParameter("leveltype"), "");
    format = Spine::optional_string(req.getParameter("format"), "ascii");
    areasource = Spine::optional_string(req.getParameter("areasource"), "");
    crs = Spine::optional_string(req.getParameter("crs"), "");

    // Either create the requested locale or use the default one constructed
    // by the Config parser. TODO: If constructing from strings is slow, we should cache locales
    // instead.

    auto opt_locale = req.getParameter("locale");
    if (!opt_locale)
      outlocale = config.defaultLocale();
    else
      outlocale = locale(opt_locale->c_str());

    timeformat = Spine::optional_string(req.getParameter("timeformat"), config.defaultTimeFormat());

    maxdistanceOptionGiven = !!req.getParameter("maxdistance");
    maxdistance =
        Spine::optional_string(req.getParameter("maxdistance"), config.defaultMaxDistance());

    keyword = Spine::optional_string(req.getParameter("keyword"), "");

    parse_inkeyword_locations(req, state);
    parse_keyword_stations(req, state);

    findnearestvalidpoint = Spine::optional_bool(req.getParameter("findnearestvalid"), false);

    parse_origintime(req);
    parse_producers(req, state);
    parse_parameters(req);

    Query::parse_levels(req);

    // wxml requires 8 parameters

    timestring = Spine::optional_string(req.getParameter("timestring"), "");
    if (format == "wxml")
    {
      timeformat = "xml";
      poptions.add(TS::ParameterFactory::instance().parse("origintime"));
      poptions.add(TS::ParameterFactory::instance().parse("xmltime"));
      poptions.add(TS::ParameterFactory::instance().parse("weekday"));
      poptions.add(TS::ParameterFactory::instance().parse("timestring"));
      poptions.add(TS::ParameterFactory::instance().parse("name"));
      poptions.add(TS::ParameterFactory::instance().parse("geoid"));
      poptions.add(TS::ParameterFactory::instance().parse("longitude"));
      poptions.add(TS::ParameterFactory::instance().parse("latitude"));
    }

    // This must be done after params is no longer being modified
    // by the above wxml code!

    Query::parse_precision(req, config);

    timeformatter.reset(Fmi::TimeFormatter::create(timeformat));

    if (!!req.getParameter("weekday"))
    {
      const string sweekdays = *req.getParameter("weekday");
      vector<string> parts;
      boost::algorithm::split(parts, sweekdays, boost::algorithm::is_any_of(","));

      for (const string& wday : parts)
      {
        int h = Fmi::stoi(wday);
        this->weekdays.push_back(h);
      }
    }

    startrow = Spine::optional_size(req.getParameter("startrow"), 0);
    maxresults = Spine::optional_size(req.getParameter("maxresults"), 0);
    groupareas = Spine::optional_bool(req.getParameter("groupareas"), true);
  }
  catch (...)
  {
    // Stack traces in journals are useless when the user has made a typo
    throw Fmi::Exception::Trace(BCP, "TimeSeries plugin failed to parse query string options!")
        .disableLogging();
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Validate the requested time options against the configured limits
 *
 * The full timestamp set used to be materialized before any limit check, so a
 * single unauthenticated request could trigger an out-of-memory condition via an
 * enormous timesteps= count, or a distant endtime combined with a tiny timestep
 * (C-6). Here we reject such requests up front, before generation is attempted.
 * The effective ceiling is request_limits.maxtimes, which defaults to a non-zero
 * value in Config.cpp (an administrator may set it to 0 to disable the limit).
 */
// ----------------------------------------------------------------------

void Query::validate_time_options(const Config& config)
{
  try
  {
    const std::size_t maxtimes = config.requestLimits().maxtimes;
    if (maxtimes == 0)
      return;  // limit explicitly disabled by the administrator

    // An explicit, unbounded timesteps= count.
    if (toptions.timeSteps && *toptions.timeSteps > maxtimes)
      throw Fmi::Exception(BCP, "Too many timesteps requested")
          .addParameter("timesteps", Fmi::to_string(*toptions.timeSteps))
          .addParameter("maxtimes", Fmi::to_string(maxtimes));

    // A distant endtime combined with a small timestep (or the default 60 minutes), or
    // with fixed times, produces just as many steps. Estimate the count from the concrete
    // request times without generating the list, and reject if it would exceed the limit.
    const auto estimate = estimate_time_count(toptions);
    if (estimate > maxtimes)
      throw Fmi::Exception(BCP, "Too many timesteps requested")
          .addParameter("timesteps", Fmi::to_string(estimate))
          .addParameter("maxtimes", Fmi::to_string(maxtimes));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Time option validation failed!");
  }
}

void Query::parse_producers(const Spine::HTTP::Request& theReq, const State& theState)
{
  try
  {
    string opt = Spine::optional_string(theReq.getParameter("model"), "");
    string opt2 = Spine::optional_string(theReq.getParameter("producer"), "");

    if (opt == "default" || opt2 == "default")
    {
      // Use default if it's forced by any option
      return;
    }

    // observation uses stationtype-parameter
    if (opt.empty() && opt2.empty())
      opt2 = Spine::optional_string(theReq.getParameter("stationtype"), "");

    std::list<std::string> resultProducers;

    // Handle time separation:: either 'model' or 'producer' keyword used
    if (!opt.empty())
      boost::algorithm::split(resultProducers, opt, boost::algorithm::is_any_of(";"));
    else if (!opt2.empty())
      boost::algorithm::split(resultProducers, opt2, boost::algorithm::is_any_of(";"));

    for (auto& p : resultProducers)
    {
      boost::algorithm::to_lower(p);
      if (p == "itmf")
      {
        p = Engine::Observation::FMI_IOT_PRODUCER;
        iot_producer_specifier = "itmf";
      }
    }

    // Verify the producer names are valid
    const auto obsProducers = getObsProducers(theState);

    // Each time period may list alternative producers for different locations
    for (const auto& tproducers : resultProducers)
    {
      std::vector<std::string> names;
      boost::algorithm::split(names, tproducers, boost::algorithm::is_any_of(","));

      for (const auto& p : names)
      {
        const auto& qEngine = theState.getQEngine();
        bool ok = qEngine.hasProducer(p);
        if (!obsProducers.empty() && !ok)
          ok = (obsProducers.find(p) != obsProducers.end());
        const auto* gridEngine = theState.getGridEngine();
        if (!ok && gridEngine)
          ok = gridEngine->isGridProducer(p);

        if (!ok)
          throw Fmi::Exception(BCP, "Unknown producer name '" + p + "'");
      }
    }

    // Now split into location parts
    for (const auto& tproducers : resultProducers)
    {
      AreaProducers producers;
      boost::algorithm::split(producers, tproducers, boost::algorithm::is_any_of(","));

      // FMI producer is deprecated, use OPENDATA instead
      // std::replace(producers.begin(), producers.end(), std::string("fmi"),
      // std::string("opendata"));

      timeproducers.push_back(producers);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief parse Level query
 *
 * Empty result implies all levels are wanted
 */
// ----------------------------------------------------------------------

void Query::parse_levels(const Spine::HTTP::Request& theReq)
{
  try
  {
    // Get the option string

    string opt = Spine::optional_string(theReq.getParameter("level"), "");
    if (!opt.empty())
    {
      levels.insert(Fmi::stoi(opt));
    }

    // Allow also "levels"
    opt = Spine::optional_string(theReq.getParameter("levels"), "");
    if (!opt.empty())
    {
      vector<string> parts;
      boost::algorithm::split(parts, opt, boost::algorithm::is_any_of(","));
      for (const string& tmp : parts)
        levels.insert(Fmi::stoi(tmp));
    }

    // Get pressures and heights to extract data

    opt = Spine::optional_string(theReq.getParameter("pressure"), "");
    if (!opt.empty())
    {
      pressures.insert(Fmi::stod(opt));
    }

    opt = Spine::optional_string(theReq.getParameter("pressures"), "");
    if (!opt.empty())
    {
      vector<string> parts;
      boost::algorithm::split(parts, opt, boost::algorithm::is_any_of(","));
      for (const string& tmp : parts)
        pressures.insert(Fmi::stod(tmp));
    }

    opt = Spine::optional_string(theReq.getParameter("height"), "");
    if (!opt.empty())
    {
      heights.insert(Fmi::stod(opt));
    }

    opt = Spine::optional_string(theReq.getParameter("heights"), "");
    if (!opt.empty())
    {
      vector<string> parts;
      boost::algorithm::split(parts, opt, boost::algorithm::is_any_of(","));
      for (const string& tmp : parts)
        heights.insert(Fmi::stod(tmp));
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Parse precision options
 */
// ----------------------------------------------------------------------

void Query::parse_precision(const Spine::HTTP::Request& req, const Config& config)
{
  try
  {
    string precname =
        Spine::optional_string(req.getParameter("precision"), config.defaultPrecision());

    const Precision& prec = config.getPrecision(precname);

    precisions.reserve(poptions.size());

    for (const TS::OptionParsers::ParameterList::value_type& p : poptions.parameters())
    {
      const auto it = prec.parameter_precisions.find(p.name());
      if (it == prec.parameter_precisions.end())
        precisions.push_back(prec.default_precision);  // unknown gets default
      else
        precisions.push_back(it->second);  // known gets configured value
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Query::parse_aggregation_intervals(const Spine::HTTP::Request& theReq)
{
  try
  {
    std::string aggregationIntervalStringBehind =
        Spine::optional_string(theReq.getParameter("interval"), "0m");
    std::string aggregationIntervalStringAhead = ("0m");

    // check if second aggregation interval is defined
    auto agg_pos = aggregationIntervalStringBehind.find(':');
    if (agg_pos != string::npos)
    {
      aggregationIntervalStringAhead = aggregationIntervalStringBehind.substr(agg_pos + 1);
      aggregationIntervalStringBehind.resize(agg_pos);
    }

    int agg_interval_behind = Spine::duration_string_to_minutes(aggregationIntervalStringBehind);
    int agg_interval_ahead = Spine::duration_string_to_minutes(aggregationIntervalStringAhead);

    if (agg_interval_behind < 0 || agg_interval_ahead < 0)
      throw Fmi::Exception(BCP, "The 'interval' option must be positive!");

    // set aggregation interval if it has not been set in parameter parser
    for (const TS::ParameterAndFunctions& paramfuncs : poptions.parameterFunctions())
    {
      set_agg_interval_behind(const_cast<TS::DataFunction&>(paramfuncs.functions.innerFunction),
                              agg_interval_behind);
      set_agg_interval_ahead(const_cast<TS::DataFunction&>(paramfuncs.functions.innerFunction),
                             agg_interval_ahead);
      set_agg_interval_behind(const_cast<TS::DataFunction&>(paramfuncs.functions.outerFunction),
                              agg_interval_behind);
      set_agg_interval_ahead(const_cast<TS::DataFunction&>(paramfuncs.functions.outerFunction),
                             agg_interval_ahead);
    }

    // store maximum aggregation intervals per parameter for later use
    for (const TS::ParameterAndFunctions& paramfuncs : poptions.parameterFunctions())
    {
      std::string paramname(paramfuncs.parameter.name());

      if (maxAggregationIntervals.find(paramname) == maxAggregationIntervals.end())
        maxAggregationIntervals.insert(make_pair(paramname, AggregationInterval(0, 0)));

      set_max_agg_interval_behind(const_cast<TS::DataFunction&>(paramfuncs.functions.innerFunction),
                                  maxAggregationIntervals[paramname].behind);
      set_max_agg_interval_ahead(const_cast<TS::DataFunction&>(paramfuncs.functions.innerFunction),
                                 maxAggregationIntervals[paramname].ahead);
      set_max_agg_interval_behind(const_cast<TS::DataFunction&>(paramfuncs.functions.outerFunction),
                                  maxAggregationIntervals[paramname].behind);
      set_max_agg_interval_ahead(const_cast<TS::DataFunction&>(paramfuncs.functions.outerFunction),
                                 maxAggregationIntervals[paramname].ahead);

      if (maxAggregationIntervals[paramname].behind > 0 ||
          maxAggregationIntervals[paramname].ahead > 0)
        timeAggregationRequested = true;
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
void remove_duplicates(std::list<std::string>& names)
{
  std::set<std::string> unique_names;
  std::list<std::string> output;

  for (const auto& name : names)
  {
    if (unique_names.find(name) == unique_names.end())
    {
      output.push_back(name);
      unique_names.insert(name);
    }
  }
  names = output;
}
}  // namespace

void Query::parse_parameters(const Spine::HTTP::Request& theReq)
{
  try
  {
    // Get the option string
    string opt =
        Spine::required_string(theReq.getParameter("param"), "The 'param' option is required!");

    // Protect against empty selection
    if (opt.empty())
      throw Fmi::Exception(BCP, "The 'param' option is empty!");

    // Split
    using Names = list<string>;
    Names tmpNames;
    boost::algorithm::split(tmpNames, opt, boost::algorithm::is_any_of(","));

    Names names;
    bool ind = true;
    uint loopCount = 0;
    while (ind)
    {
      loopCount++;
      if (loopCount > 10)
        throw Fmi::Exception(BCP, "The alias definitions seem to contain an eternal loop!");

      ind = false;
      names.clear();

      for (const auto& tmpName : tmpNames)
      {
        std::string alias;
        if (itsAliasFileCollectionPtr->getAlias(tmpName, alias))
        {
          Names tmp;
          boost::algorithm::split(tmp, alias, boost::algorithm::is_any_of(","));
          for (const auto& tt : tmp)
            names.push_back(tt);

          ind = true;
        }
        else if (itsAliasFileCollectionPtr->replaceAlias(tmpName, alias))
        {
          Names tmp;
          boost::algorithm::split(tmp, alias, boost::algorithm::is_any_of(","));
          for (const auto& tt : tmp)
            names.push_back(tt);

          ind = true;
        }
        else
        {
          names.push_back(tmpName);
        }
      }

      if (ind)
        tmpNames = names;
    }

    remove_duplicates(names);

    // Validate and convert
    for (const string& paramname : names)
    {
      try
      {
        TS::ParameterAndFunctions paramfuncs =
            TS::ParameterFactory::instance().parseNameAndFunctions(paramname, true);

        poptions.add(paramfuncs.parameter, paramfuncs.functions);
      }
      catch (...)
      {
        throw Fmi::Exception(BCP, "Parameter parsing failed for '" + paramname + "'!", nullptr);
      }
    }
    poptions.expandParameter("data_source");

    parse_aggregation_intervals(theReq);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Query::parse_attr(const Spine::HTTP::Request& theReq)
{
  try
  {
    string attr = Spine::optional_string(theReq.getParameter("attr"), "");
    if (!attr.empty())
    {
      bool ind = true;
      uint loopCount = 0;
      while (ind)
      {
        loopCount++;
        if (loopCount > 10)
          throw Fmi::Exception(BCP, "The alias definitions seem to contain an eternal loop!");

        ind = false;
        std::string alias;
        if (itsAliasFileCollectionPtr->replaceAlias(attr, alias))
        {
          attr = alias;
          ind = true;
        }
      }

      std::vector<std::string> partList;
      splitString(attr, ';', partList);
      for (const auto& part : partList)
      {
        std::vector<std::string> list;
        const std::size_t pos = part.find(":");
        if (pos != std::string::npos)
        {
          std::string name = part.substr(0, pos);
          std::string value = part.substr(pos + 1);
          attributeList.addAttribute(name, value);
        }
      }
    }
    // ### Attribute list ( attr=name1:value1,name2:value2,name3:$(alias1) )
    // attributeList.print(std::cout,0,0);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool Query::parse_grib_loptions(const State& state)
{
  try
  {
    T::Attribute* v1 = attributeList.getAttributeByNameEnd("Grib1.IndicatorSection.EditionNumber");
    T::Attribute* v2 = attributeList.getAttributeByNameEnd("Grib2.IndicatorSection.EditionNumber");

    T::Attribute* lat = attributeList.getAttributeByNameEnd("LatitudeOfFirstGridPoint");
    T::Attribute* lon = attributeList.getAttributeByNameEnd("LongitudeOfFirstGridPoint");

    if (v1 != nullptr && lat != nullptr && lon != nullptr)
    {
      // Using coordinate that is inside the GRIB1 grid

      double latitude = toDouble(lat->mValue.c_str()) / 1000;
      double longitude = toDouble(lon->mValue.c_str()) / 1000;

      std::string val = std::to_string(latitude) + "," + std::to_string(longitude);
      Spine::HTTP::Request tmpReq;
      tmpReq.addParameter("latlon", val);
      loptions = std::make_shared<Engine::Geonames::LocationOptions>(
          state.getGeoEngine().parseLocations(tmpReq));
      return true;
    }
    if (v2 != nullptr && lat != nullptr && lon != nullptr)
    {
      // Using coordinate that is inside the GRIB2 grid

      double latitude = toDouble(lat->mValue.c_str()) / 1000000;
      double longitude = toDouble(lon->mValue.c_str()) / 1000000;

      std::string val = std::to_string(latitude) + "," + std::to_string(longitude);
      Spine::HTTP::Request tmpReq;
      tmpReq.addParameter("latlon", val);
      loptions = std::make_shared<Engine::Geonames::LocationOptions>(
          state.getGeoEngine().parseLocations(tmpReq));
      return true;
    }

    return false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Query::parse_inkeyword_locations(const Spine::HTTP::Request& theReq, const State& state)
{
  try
  {
    auto searchName = theReq.getParameterList("inkeyword");
    if (!searchName.empty())
    {
      for (const std::string& key : searchName)
      {
        Locus::QueryOptions opts;
        opts.SetLanguage(language);
        Spine::LocationList places = state.getGeoEngine().keywordSearch(opts, key);
        if (places.empty())
          throw Fmi::Exception(BCP, "No locations for keyword " + std::string(key) + " found");
        inKeywordLocations.insert(inKeywordLocations.end(), places.begin(), places.end());
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Collect the keyword locations which are stations
 *
 * A keyword is a curated list of locations. If a location is a station, the
 * station itself is wanted and a nearby station must not be substituted for it,
 * unless maxdistance or numberofstations is given explicitly.
 */
// ----------------------------------------------------------------------

void Query::parse_keyword_stations(const Spine::HTTP::Request& theReq, const State& state)
{
  try
  {
#ifndef WITHOUT_OBSERVATION
    if (maxdistanceOptionGiven || numberofstationsOptionGiven)
      return;

    for (const std::string& keywords : theReq.getParameterList("keyword"))
    {
      std::vector<std::string> parts;
      boost::algorithm::split(parts, keywords, boost::algorithm::is_any_of(","));
      for (const auto& key : parts)
      {
        Locus::QueryOptions opts;
        opts.SetLanguage(language);
        for (const auto& loc : state.getGeoEngine().keywordSearch(opts, key))
          if (loc->fmisid)
            keywordStationGeoids.insert(loc->geoid);
      }
    }
#endif
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Query::parse_origintime(const Spine::HTTP::Request& theReq)
{
  try
  {
    std::optional<std::string> tmp = theReq.getParameter("origintime");
    if (tmp)
    {
      if (*tmp == "latest" || *tmp == "newest")
        origintime = Fmi::DateTime(Fmi::DateTime::POS_INFINITY);
      else if (*tmp == "oldest")
        origintime = Fmi::DateTime(Fmi::DateTime::NEG_INFINITY);
      else
        origintime = Fmi::TimeParser::parse(*tmp);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

double Query::maxdistance_kilometers() const
{
  return Fmi::DistanceParser::parse_kilometer(maxdistance);
}

double Query::maxdistance_meters() const
{
  return Fmi::DistanceParser::parse_meter(maxdistance);
}

}  // namespace TimeSeries
}  // namespace Plugin
}  // namespace SmartMet

// ======================================================================
