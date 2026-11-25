// ======================================================================
/*!
 * \brief Smartmet GridQuery interface
 */
// ======================================================================

#pragma once

#include "Producers.h"
#include <grid-content/queryServer/definition/QueryStreamer.h>
#include <grid-files/common/Typedefs.h>
#include <grid-files/grid/Typedefs.h>
#include <macgyver/DateTime.h>
#include <macgyver/LocalDateTime.h>
#include <spine/Location.h>
#include <timeseries/TimeSeriesGeneratorOptions.h>
#include <timeseries/TimeSeriesInclude.h>
#include <timeseries/TimeSeriesUtility.h>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace Fmi
{
class TimeZones;
}  // namespace Fmi
namespace SmartMet::Engine::Grid
{
class Engine;
}  // namespace SmartMet::Engine::Grid
namespace SmartMet::Plugin::TimeSeries
{
class ProducerDataPeriod;
class State;
struct Query;
}  // namespace SmartMet::Plugin::TimeSeries
namespace SmartMet::QueryServer
{
class Query;
class QueryParameter;
}  // namespace SmartMet::QueryServer
namespace SmartMet::Spine
{
class Parameter;
}  // namespace SmartMet::Spine
namespace SmartMet::TimeSeries
{
struct RequestLimits;
}  // namespace SmartMet::TimeSeries
namespace SmartMet::T
{
class Coordinate;
}  // namespace SmartMet::T

namespace SmartMet
{
namespace Plugin
{
namespace TimeSeries
{

class GridInterface
{
  public:
                      GridInterface(Engine::Grid::Engine* engine,
                                    const Fmi::TimeZones& timezones,
                                    const TS::RequestLimits& requestLimits);
                      GridInterface() = delete;
                      GridInterface(const GridInterface& other) = delete;
                      GridInterface(GridInterface&& other) = delete;
    virtual           ~GridInterface() = default;

      GridInterface&  operator=(const GridInterface& other) = delete;
      GridInterface&  operator=(GridInterface&& other) = delete;

      bool            containsGridProducer(const AreaProducers& areaproducers);
      bool            containsParameterWithGridProducer(const Query& masterquery);
      bool            isGridProducer(const std::string& producer);

      static bool     isValidDefaultRequest(const std::vector<uint>& defaultGeometries,
                        const std::vector<std::vector<T::Coordinate>>& polygonPath,T::GeometryId_set& geometryIdList);

      void processGridQuery(const State& state,
                            Query& query,
                            TS::OutputData& outputData,
                            const QueryServer::QueryStreamer_sptr& queryStreamer,
                            const AreaProducers& areaproducers,
                            const ProducerDataPeriod& producerDataPeriod,
                            const Spine::TaggedLocation& tloc,
                            const Spine::LocationPtr& loc,
                            const std::string& country,
                            const T::GeometryId_set& geometryIdList,
                            const std::vector<std::vector<T::Coordinate>>& polygonPath);

     private:
      void exteractCoordinatesAndAggrecationTimes(
          const std::shared_ptr<QueryServer::Query>& gridQuery,
          const Fmi::TimeZonePtr& tz,
          T::Coordinate_vec& coordinates,
          std::set<Fmi::LocalDateTime>& aggregationTimes);

      void exteractQueryResult(const std::shared_ptr<QueryServer::Query>& gridQuery,
                               const State& state,
                               Query& masterquery,
                               TS::OutputData& outputData,
                               const QueryServer::QueryStreamer_sptr& queryStreamer,
                               const AreaProducers& areaproducers,
                               const Fmi::TimeZonePtr& tz,
                               const Spine::TaggedLocation& tloc,
                               const Spine::LocationPtr& loc,
                               const std::string& country,
                               int levelId,
                               double level);

      void            getDataTimes(const AreaProducers& areaproducers,std::string& startTime,std::string& endTime);
      static int      getParameterIndex(QueryServer::Query& gridQuery, const std::string& param);

      void findLevelId(const Query& masterquery,
                       const AreaProducers& areaproducers,
                       int& levelId,
                       std::string& geometryIdStr);
      void findLevels(const Query& masterquery,
                      const AreaProducers& areaproducers,
                      uint mode,
                      int& levelId,
                      std::vector<double>& levels);

      static void     insertFileQueries(QueryServer::Query& query,const QueryServer::QueryStreamer_sptr& queryStreamer);
      bool            isBuildInParameter(const char *parameter);
      void            setParameterName(QueryServer::QueryParameter& qParam, const Spine::Parameter& param);

      void            prepareProducer(QueryServer::Query& gridQuery,const Query& masterquery,int origLevelId,
                        const AreaProducers& areaproducers,int& levelId,int& geometryId);

      void            prepareGeneration(QueryServer::Query& gridQuery,const Query& masterquery,
                        bool& sameParamAnalysisTime);

      void prepareLocation(QueryServer::Query& gridQuery,
                           const Query& masterquery,
                           const Spine::LocationPtr& loc,
                           const T::GeometryId_set& geometryIdList,
                           const std::vector<std::vector<T::Coordinate>>& polygonPath,
                           uchar& locationType);

      void            prepareQueryTimes(QueryServer::Query& gridQuery,const Query& masterquery,
                        const AreaProducers& areaproducers,const Spine::LocationPtr& loc);

      bool            prepareDataIndependentQueryTimes(QueryServer::Query& gridQuery,
                        const Query& masterquery,const AreaProducers& areaproducers,
                        const Fmi::TimeZonePtr& tz,const Fmi::DateTime& latestTimeUTC);

      TS::TimeSeriesGeneratorOptions::TimeList getGenerationDataTimes(
                        const QueryServer::Query& gridQuery,const AreaProducers& areaproducers);

      void            prepareQueryParameters(QueryServer::Query& gridQuery,const Query& masterquery,
                        uint mode,int levelId,int geometryId,uchar locationType,bool sameParamAnalysisTime,
                        double origLevel,const AreaProducers& areaproducers);

      void prepareGridQuery(QueryServer::Query& gridQuery,
                            const Query& masterquery,
                            uint mode,
                            int origLevelId,
                            double origLevel,
                            const AreaProducers& areaproducers,
                            const Spine::TaggedLocation& tloc,
                            const Spine::LocationPtr& loc,
                            const T::GeometryId_set& geometryIdList,
                            const std::vector<std::vector<T::Coordinate>>& polygonPath);

      Engine::Grid::Engine* itsGridEngine;
      const Fmi::TimeZones& itsTimezones;
      const TS::RequestLimits& itsRequestLimits;

};  // class GridInterface

}  // namespace TimeSeries
}  // namespace Plugin
}  // namespace SmartMet

// ======================================================================
