/******************************************************************************
 *
 * Project:  AmigoCloud Translator
 * Purpose:  Implements OGRAmigoCloudTableLayer class.
 * Author:   Even Rouault, <even dot rouault at spatialys.com>
 *
 ******************************************************************************
 * Copyright (c) 2015, Victor Chernetsky, <victor at amigocloud dot com>
 *
 * SPDX-License-Identifier: MIT
 ****************************************************************************/

#include "cpl_multiproc.h"  // CPLSleep()

#include "cpl_json.h"
#include "cpl_time.h"
#include "ogr_amigocloud.h"
#include "ogr_p.h"
#include "ogr_pgdump.h"
#include "ogrlibjsonutils.h"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <sstream>
#include <iomanip>

/************************************************************************/
/*                   OGRAMIGOCLOUDEscapeIdentifier( )                   */
/************************************************************************/

CPLString OGRAMIGOCLOUDEscapeIdentifier(const char *pszStr)
{
    CPLString osStr;

    osStr += "\"";

    char ch = '\0';
    for (int i = 0; (ch = pszStr[i]) != '\0'; i++)
    {
        if (ch == '"')
            osStr.append(1, ch);
        osStr.append(1, ch);
    }

    osStr += "\"";

    return osStr;
}

/************************************************************************/
/*                     OGRAMIGOCLOUDEscapeLiteral()                     */
/************************************************************************/

static CPLString OGRAMIGOCLOUDEscapeLiteral(const char *pszStr)
{
    return CPLString(pszStr).replaceAll("'", "''");
}

std::string OGRAMIGOCLOUDJsonEncode(const std::string &s)
{
    std::ostringstream o;
    for (auto c = s.cbegin(); c != s.cend(); c++)
    {
        switch (*c)
        {
            case '"':
                o << "\\\"";
                break;
            case '\\':
                o << "\\\\";
                break;
            case '\b':
                o << "\\b";
                break;
            case '\f':
                o << "\\f";
                break;
            case '\n':
                o << "\\n";
                break;
            case '\r':
                o << "\\r";
                break;
            case '\t':
                o << "\\t";
                break;
            default:
                if (static_cast<unsigned char>(*c) <= 0x1f)
                {
                    o << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                      << (int)*c;
                }
                else
                {
                    o << *c;
                }
        }
    }
    return o.str();
}

/************************************************************************/
/*                             FormatReal()                             */
/*                                                                      */
/*      Text form of a number, which has to be quoted if not finite.    */
/************************************************************************/

static std::string FormatReal(double dfValue)
{
    if (std::isnan(dfValue))
        return "NaN";
    if (std::isinf(dfValue))
        return dfValue > 0 ? "Infinity" : "-Infinity";
    std::string osValue = CPLSPrintf("%.15g", dfValue);
    if (CPLAtof(osValue.c_str()) != dfValue)
        osValue = CPLSPrintf("%.17g", dfValue);
    return osValue;
}

/************************************************************************/
/*                          GetFieldAsText()                            */
/*                                                                      */
/*      Same as OGRFeature::GetFieldAsString(), but in UTC for a date   */
/*      with a known time zone. The server ignores the time zone.       */
/************************************************************************/

static std::string GetFieldAsText(const OGRFeature *poFeature, int iField)
{
    int nTZFlag = 0;
    float fSecond = 0;
    struct tm brokendown = {};
    if (poFeature->GetFieldDefnRef(iField)->GetType() != OFTDateTime ||
        !poFeature->GetFieldAsDateTime(iField, &brokendown.tm_year,
                                       &brokendown.tm_mon, &brokendown.tm_mday,
                                       &brokendown.tm_hour, &brokendown.tm_min,
                                       &fSecond, &nTZFlag) ||
        nTZFlag <= OGR_TZFLAG_MIXED_TZ)
    {
        return poFeature->GetFieldAsString(iField);
    }

    brokendown.tm_year -= 1900;
    brokendown.tm_mon -= 1;
    // One unit of the flag is 15 minutes
    CPLUnixTimeToYMDHMS(CPLYMDHMSToUnixTime(&brokendown) -
                            (nTZFlag - OGR_TZFLAG_UTC) * 15 * 60,
                        &brokendown);
    return CPLSPrintf("%04d-%02d-%02d %02d:%02d:%06.3f+00",
                      brokendown.tm_year + 1900, brokendown.tm_mon + 1,
                      brokendown.tm_mday, brokendown.tm_hour, brokendown.tm_min,
                      fSecond);
}

/************************************************************************/
/*                           GeometryToEWKB()                           */
/*                                                                      */
/*      Convert to the type of the column if possible, as the server    */
/*      refuses other types. Return an empty string otherwise.          */
/************************************************************************/

static std::string GeometryToEWKB(const OGRGeometry *poGeom,
                                  const OGRGeomFieldDefn *poGeomFieldDefn)
{
    const OGRwkbGeometryType eTargetType = poGeomFieldDefn->GetType();
    std::unique_ptr<OGRGeometry> poNewGeom;
    if (wkbFlatten(eTargetType) != wkbUnknown &&
        poGeom->getGeometryType() != eTargetType)
    {
        const OGRwkbGeometryType eFlatType =
            wkbFlatten(poGeom->getGeometryType());
        const OGRwkbGeometryType eFlatTargetType = wkbFlatten(eTargetType);
        if (eFlatType != eFlatTargetType &&
            OGR_GT_GetCollection(eFlatType) != eFlatTargetType)
        {
            CPLError(CE_Failure, CPLE_NotSupported,
                     "A geometry of type %s cannot be written in column %s of "
                     "type %s",
                     OGRGeometryTypeToName(poGeom->getGeometryType()),
                     poGeomFieldDefn->GetNameRef(),
                     OGRGeometryTypeToName(eTargetType));
            return std::string();
        }
        if (OGR_GT_HasZ(poGeom->getGeometryType()) && !OGR_GT_HasZ(eTargetType))
        {
            CPLErrorOnce(CE_Warning, CPLE_AppDefined,
                         "Z values are not written, since column %s is 2D",
                         poGeomFieldDefn->GetNameRef());
        }
        poNewGeom = OGRGeometryFactory::forceTo(
            std::unique_ptr<OGRGeometry>(poGeom->clone()), eTargetType);
        if (poNewGeom == nullptr)
            return std::string();
        // Does nothing if forceTo() has already done it
        poNewGeom->set3D(OGR_GT_HasZ(eTargetType));
        poNewGeom->setMeasured(OGR_GT_HasM(eTargetType));
        poGeom = poNewGeom.get();
    }

    int nSRID =
        cpl::down_cast<const OGRAmigoCloudGeomFieldDefn *>(poGeomFieldDefn)
            ->nSRID;
    if (nSRID == 0)
        nSRID = 4326;
    char *pszEWKB = OGRGeometryToHexEWKB(poGeom, nSRID, 2, 2);
    const std::string osEWKB(pszEWKB);
    CPLFree(pszEWKB);
    return osEWKB;
}

/************************************************************************/
/*                           GetEscapedSize()                           */
/*                                                                      */
/*      Upper bound of the size of a string in a URL. The server        */
/*      refuses requests of more than 4094 bytes. The columns and the   */
/*      WHERE clause can use nMaxEscapedSize, which leaves room for     */
/*      the rest: path, names of the table and of the key, token.       */
/************************************************************************/

constexpr size_t nMaxEscapedSize = 3400;

static size_t GetEscapedSize(const std::string &osStr)
{
    size_t nSize = 0;
    for (const char ch : osStr)
        nSize += isalnum(static_cast<unsigned char>(ch)) ? 1 : 3;
    return nSize;
}

/************************************************************************/
/*                          GenerateAmigoId()                           */
/*                                                                      */
/*      Random UUID, written as 32 hexadecimal characters.              */
/************************************************************************/

static std::string GenerateAmigoId()
{
    std::random_device oRandom;
    const uint32_t anValues[4] = {oRandom(), oRandom(), oRandom(), oRandom()};
    return CPLSPrintf("%08x%04x4%03x%04x%04x%08x", anValues[0],
                      anValues[1] >> 16, anValues[1] & 0xfff,
                      ((anValues[2] >> 16) & 0x3fff) | 0x8000,
                      anValues[2] & 0xffff, anValues[3]);
}

/************************************************************************/
/*                      OGRAmigoCloudTableLayer()                       */
/************************************************************************/

OGRAmigoCloudTableLayer::OGRAmigoCloudTableLayer(
    OGRAmigoCloudDataSource *poDSIn, const char *pszId, const char *pszName)
    : OGRAmigoCloudLayer(poDSIn), osDatasetId(CPLString(pszId)), nNextFID(-1),
      bDeferredCreation(FALSE)
{
    osTableName = CPLString("dataset_") + osDatasetId;
    osName = pszName ? pszName : pszId;
    SetDescription(osName);
    SetMetadataItem(OLMD_FID64, "YES");
    nMaxChunkSize = static_cast<size_t>(
        std::clamp(
            CPLAtof(CPLGetConfigOption("AMIGOCLOUD_MAX_CHUNK_SIZE", "15")), 0.0,
            1024.0) *
        1024 * 1024);
}

/************************************************************************/
/*                      ~OGRAmigoCloudTableLayer()                      */
/************************************************************************/

OGRAmigoCloudTableLayer::~OGRAmigoCloudTableLayer()

{
}

/************************************************************************/
/*                             SyncToDisk()                             */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::SyncToDisk()
{
    if (bDeferredCreation && RunDeferredCreationIfNecessary() != OGRERR_NONE)
        return OGRERR_FAILURE;
    return FlushDeferredInsert();
}

/************************************************************************/
/*                        GetLayerDefnInternal()                        */
/************************************************************************/

OGRFeatureDefn *
OGRAmigoCloudTableLayer::GetLayerDefnInternal(CPL_UNUSED json_object *poObjIn)
{
    if (poFeatureDefn != nullptr)
    {
        return poFeatureDefn;
    }

    osBaseSQL.Printf("SELECT * FROM %s",
                     OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str());
    EstablishLayerDefn(osTableName, nullptr);

    osSELECTWithoutWHERE = osBaseSQL;

    ReadSchema();

    return poFeatureDefn;
}

/************************************************************************/
/*                             ReadSchema()                             */
/*                                                                      */
/*      Complete the layer definition with the geometry types, and the  */
/*      constraints and default values of the fields.                   */
/************************************************************************/

void OGRAmigoCloudTableLayer::ReadSchema()
{
    json_object *poObj = nullptr;
    {
        // The layer can be used without this information
        CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
        poObj = poDS->RunGET((std::string(poDS->GetAPIURL()) + "/projects/" +
                              poDS->GetProjectId() + "/datasets/" +
                              osDatasetId + "/schema")
                                 .c_str());
    }
    json_object *poSchema =
        poObj ? CPL_json_object_object_get(poObj, "schema") : nullptr;
    if (poSchema == nullptr ||
        json_object_get_type(poSchema) != json_type_array)
    {
        CPLDebug("AMIGOCLOUD", "Cannot read the schema of dataset %s",
                 osDatasetId.c_str());
        json_object_put(poObj);
        return;
    }

    const auto nColumns = json_object_array_length(poSchema);
    for (auto i = decltype(nColumns){0}; i < nColumns; ++i)
    {
        json_object *poColumn = json_object_array_get_idx(poSchema, i);
        const char *pszName = json_object_get_string(
            CPL_json_object_object_get(poColumn, "name"));
        // amigo_id is mandatory, but generated by the driver
        if (pszName == nullptr || osFIDColName == pszName)
            continue;

        json_object *poNullable =
            CPL_json_object_object_get(poColumn, "nullable");
        const bool bNullable =
            poNullable == nullptr || json_object_get_boolean(poNullable);

        const int iGeomField = poFeatureDefn->GetGeomFieldIndex(pszName);
        if (iGeomField >= 0)
        {
            OGRGeomFieldDefn *poGeomFieldDefn =
                poFeatureDefn->GetGeomFieldDefn(iGeomField);
            const char *pszType = json_object_get_string(
                CPL_json_object_object_get(poColumn, "geometry_type"));
            if (pszType != nullptr)
                poGeomFieldDefn->SetType(OGRFromOGCGeomType(pszType));
            poGeomFieldDefn->SetNullable(bNullable);
            continue;
        }

        const int iField = poFeatureDefn->GetFieldIndex(pszName);
        if (iField < 0)
            continue;
        OGRFieldDefn *poFieldDefn = poFeatureDefn->GetFieldDefn(iField);
        poFieldDefn->SetNullable(bNullable);

        const char *pszDefault = json_object_get_string(
            CPL_json_object_object_get(poColumn, "default"));
        if (pszDefault == nullptr || pszDefault[0] == '\0')
            continue;
        if (EQUAL(pszDefault, "GENERATE_UUID") || EQUAL(pszDefault, "SEQUENCE"))
        {
            // The server generates the value, so the field is not mandatory
            poFieldDefn->SetNullable(TRUE);
        }
        else if (poFieldDefn->GetType() == OFTString)
        {
            poFieldDefn->SetDefault(
                ("'" + OGRAMIGOCLOUDEscapeLiteral(pszDefault) + "'").c_str());
        }
        else if (poFieldDefn->GetSubType() == OFSTBoolean)
        {
            poFieldDefn->SetDefault(CPLTestBool(pszDefault) ? "1" : "0");
        }
        else if (CPLGetValueType(pszDefault) != CPL_VALUE_STRING)
        {
            poFieldDefn->SetDefault(pszDefault);
        }
    }
    json_object_put(poObj);
}

/************************************************************************/
/*                          SetIgnoredFields()                          */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::SetIgnoredFields(CSLConstList papszFields)
{
    // The rows already received may not have the columns needed now
    ResetReading();
    return OGRAmigoCloudLayer::SetIgnoredFields(papszFields);
}

/************************************************************************/
/*                             GetColumns()                             */
/*                                                                      */
/*      List the columns to read, or "*" if no field is ignored.        */
/************************************************************************/

std::string OGRAmigoCloudTableLayer::GetColumns() const
{
    bool bIgnored = false;
    std::string osColumns = OGRAMIGOCLOUDEscapeIdentifier(osFIDColName);
    for (int i = 0; i < poFeatureDefn->GetFieldCount(); i++)
    {
        const OGRFieldDefn *poFieldDefn = poFeatureDefn->GetFieldDefn(i);
        if (osFIDColName == poFieldDefn->GetNameRef())
            continue;
        if (poFieldDefn->IsIgnored())
            bIgnored = true;
        else
            osColumns +=
                ", " + OGRAMIGOCLOUDEscapeIdentifier(poFieldDefn->GetNameRef());
    }
    for (int i = 0; i < poFeatureDefn->GetGeomFieldCount(); i++)
    {
        const OGRGeomFieldDefn *poFieldDefn =
            poFeatureDefn->GetGeomFieldDefn(i);
        // The spatial filter needs the geometry
        if (poFieldDefn->IsIgnored() &&
            !(m_poFilterGeom != nullptr && i == m_iGeomFieldFilter))
            bIgnored = true;
        else
            osColumns +=
                ", " + OGRAMIGOCLOUDEscapeIdentifier(poFieldDefn->GetNameRef());
    }

    return bIgnored && GetEscapedSize(osColumns) + GetEscapedSize(osWHERE) <=
                           nMaxEscapedSize
               ? osColumns
               : "*";
}

/************************************************************************/
/*                           RunFilteredSQL()                           */
/*                                                                      */
/*      Run a query that uses osWHERE. ST_Intersects() fails with       */
/*      geometry collections and some invalid geometries. One such row  */
/*      is enough for the server to refuse the query, so if it does,    */
/*      return nullptr without an error and set osWHERE to only test    */
/*      the bounding box. The caller must then try again.               */
/************************************************************************/

json_object *OGRAmigoCloudTableLayer::RunFilteredSQL(const char *pszSQL,
                                                     int nLimit)
{
    if (!bWhereHasIntersects)
        return poDS->RunSQL(pszSQL, nLimit);

    CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
    json_object *poObj = poDS->RunSQL(pszSQL, nLimit);
    if (poObj == nullptr)
    {
        CPLDebug("AMIGOCLOUD",
                 "Query with ST_Intersects() refused, using the bounding box");
        bIntersectsRefused = true;
        BuildWhere();
    }
    return poObj;
}

/************************************************************************/
/*                          FetchNewFeatures()                          */
/************************************************************************/

json_object *OGRAmigoCloudTableLayer::FetchNewFeatures(GIntBig)
{
    // Start after the last row read, rather than using an offset: rows would
    // be skipped if some are deleted while reading.
    const CPLString osKey(OGRAMIGOCLOUDEscapeIdentifier(osFIDColName));
    CPLString osSQL("SELECT " + GetColumns() + " FROM " +
                    OGRAMIGOCLOUDEscapeIdentifier(osTableName));
    const char *pszSeparator = " WHERE ";
    if (!osWHERE.empty())
    {
        osSQL += pszSeparator + osWHERE;
        pszSeparator = " AND ";
    }
    if (!osLastAmigoId.empty())
    {
        osSQL += pszSeparator + osKey + " > '" +
                 OGRAMIGOCLOUDEscapeLiteral(osLastAmigoId.c_str()) + "'";
    }
    osSQL += " ORDER BY " + osKey;

    // Do not test the rows again: GDAL may not agree about shapes that only
    // touch the filter, and the feature count would then be different.
    bSpatialFilterDone = bWhereHasIntersects;
    json_object *poObj = RunFilteredSQL(osSQL, nPageSize);
    if (poObj == nullptr && bSpatialFilterDone)
        return FetchNewFeatures(0);
    json_object *poRows =
        poObj ? CPL_json_object_object_get(poObj, "data") : nullptr;
    if (poRows != nullptr && json_object_get_type(poRows) == json_type_array &&
        json_object_array_length(poRows) > 0)
    {
        const char *pszLast = json_object_get_string(CPL_json_object_object_get(
            json_object_array_get_idx(poRows,
                                      json_object_array_length(poRows) - 1),
            osFIDColName));
        if (pszLast == nullptr)
        {
            // Would read the same rows forever
            CPLError(CE_Failure, CPLE_AppDefined,
                     "Row without %s in dataset %s", osFIDColName.c_str(),
                     osDatasetId.c_str());
            json_object_put(poObj);
            return nullptr;
        }
        osLastAmigoId = pszLast;
    }
    return poObj;
}

/************************************************************************/
/*                            ResetReading()                            */
/************************************************************************/

void OGRAmigoCloudTableLayer::ResetReading()
{
    osLastAmigoId.clear();
    OGRAmigoCloudLayer::ResetReading();
}

/************************************************************************/
/*                             GetAmigoId()                             */
/*                                                                      */
/*      Return the amigo_id of a FID, or an empty string if there is    */
/*      no such row.                                                    */
/************************************************************************/

std::string OGRAmigoCloudTableLayer::GetAmigoId(GIntBig nFID)
{
    auto oIter = mFIDs.find(nFID);
    if (oIter == mFIDs.end() && nFID >= 0 &&
        nFID < (static_cast<GIntBig>(1) << (4 * AMIGOCLOUD_FID_DIGITS)))
    {
        const std::string osPrefix =
            CPLSPrintf("%0*llx", AMIGOCLOUD_FID_DIGITS,
                       static_cast<unsigned long long>(nFID));
        constexpr int nOthers =
            AMIGOCLOUD_AMIGO_ID_DIGITS - AMIGOCLOUD_FID_DIGITS;
        const CPLString osKey(OGRAMIGOCLOUDEscapeIdentifier(osFIDColName));
        json_object *poObj = poDS->RunSQL(
            ("SELECT " + osKey + " FROM " +
             OGRAMIGOCLOUDEscapeIdentifier(osTableName) + " WHERE " + osKey +
             " >= '" + osPrefix + std::string(nOthers, '0') + "' AND " + osKey +
             " <= '" + osPrefix + std::string(nOthers, 'f') + "'")
                .c_str(),
            2);
        json_object *poRows =
            poObj ? CPL_json_object_object_get(poObj, "data") : nullptr;
        if (poRows != nullptr &&
            json_object_get_type(poRows) == json_type_array)
        {
            const auto nRows = json_object_array_length(poRows);
            for (auto i = decltype(nRows){0}; i < nRows; ++i)
            {
                const char *pszAmigoId =
                    json_object_get_string(CPL_json_object_object_get(
                        json_object_array_get_idx(poRows, i), osFIDColName));
                if (pszAmigoId != nullptr)
                    RegisterAmigoId(pszAmigoId);
            }
        }
        json_object_put(poObj);
        oIter = mFIDs.find(nFID);
    }
    if (oIter == mFIDs.end())
        return std::string();
    if (oIter->second.empty())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Several rows of dataset %s have the FID " CPL_FRMT_GIB,
                 osDatasetId.c_str(), nFID);
    }
    return oIter->second;
}

/************************************************************************/
/*                         GetNextRawFeature()                          */
/************************************************************************/

OGRFeature *OGRAmigoCloudTableLayer::GetNextRawFeature()
{
    if (bDeferredCreation && RunDeferredCreationIfNecessary() != OGRERR_NONE)
        return nullptr;
    FlushDeferredInsert();
    return OGRAmigoCloudLayer::GetNextRawFeature();
}

/************************************************************************/
/*                         SetAttributeFilter()                         */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::SetAttributeFilter(const char *pszQuery)

{
    GetLayerDefn();

    if (pszQuery == nullptr)
        osQuery = "";
    else
    {
        osQuery = "(";
        osQuery += pszQuery;
        osQuery += ")";
    }

    BuildWhere();

    ResetReading();

    return OGRERR_NONE;
}

/************************************************************************/
/*                         ISetSpatialFilter()                          */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::ISetSpatialFilter(int iGeomField,
                                                  const OGRGeometry *poGeomIn)

{
    m_iGeomFieldFilter = iGeomField;

    if (InstallFilter(poGeomIn))
    {
        bIntersectsRefused = false;
        BuildWhere();

        ResetReading();
    }
    return OGRERR_NONE;
}

/************************************************************************/
/*                        FlushDeferredInsert()                         */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::FlushDeferredInsert()

{
    if (vsDeferredInsertChangesets.empty())
        return OGRERR_NONE;

    std::stringstream url;
    url << std::string(poDS->GetAPIURL())
        << "/users/0/projects/" + std::string(poDS->GetProjectId()) +
               "/datasets/" + osDatasetId + "/submit_change";

    std::stringstream query;

    query << "{\"type\":\"DML\",\"entity\":\"" << osTableName << "\",";
    query << "\"parent\":null,\"action\":\"INSERT\",\"data\":[";

    int counter = 0;
    for (size_t i = 0; i < vsDeferredInsertChangesets.size(); i++)
    {
        if (counter > 0)
            query << ",";
        query << vsDeferredInsertChangesets[i].c_str();
        counter++;
    }
    query << "]}";

    std::stringstream changeset;
    changeset << "{\"change\": \"" << OGRAMIGOCLOUDJsonEncode(query.str())
              << "\"}";

    json_object *poObj =
        poDS->RunPOST(url.str().c_str(), changeset.str().c_str());
    const char *pszJobId =
        poObj != nullptr
            ? json_object_get_string(CPL_json_object_object_get(poObj, "job"))
            : nullptr;
    OGRAmigoCloudDataSource::Change sChange;
    sChange.osMarker = osFirstDeferredAmigoId;
    // The server inserts all the rows of a request, or none
    sChange.oIsDone = [this]()
    {
        json_object *poReply = poDS->RunSQL(
            CPLSPrintf("SELECT amigo_id FROM %s WHERE amigo_id = '%s'",
                       OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str(),
                       osFirstDeferredAmigoId.c_str()));
        const bool bFound = OGRAMIGOCLOUDGetSingleRow(poReply) != nullptr;
        json_object_put(poReply);
        return bFound;
    };
    const OGRErr eErr =
        pszJobId != nullptr && poDS->WaitForJob(pszJobId, sChange)
            ? OGRERR_NONE
            : OGRERR_FAILURE;
    json_object_put(poObj);

    if (eErr != OGRERR_NONE)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "%d feature(s) could not be inserted in dataset %s",
                 static_cast<int>(vsDeferredInsertChangesets.size()),
                 osDatasetId.c_str());
    }

    vsDeferredInsertChangesets.clear();
    nDeferredSize = 0;
    nNextFID = -1;
    return eErr;
}

/************************************************************************/
/*                          LaunderFieldName()                          */
/*                                                                      */
/*      The server only accepts letters, digits and underscores, and    */
/*      converts names to lowercase.                                    */
/************************************************************************/

static CPLString LaunderFieldName(const char *pszName)
{
    char *pszLaundered = OGRPGCommonLaunderName(pszName, "AMIGOCLOUD", false);
    CPLString osName(pszLaundered);
    CPLFree(pszLaundered);

    for (size_t i = 0; i < osName.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(osName[i]);
        if (ch < 128)
        {
            if (!isalnum(ch))
                osName[i] = '_';
        }
        else if (ch == 0xC3 && i + 1 < osName.size())
        {
            // Accented uppercase letters, from U+00C0 to U+00DE. 0x97 is the
            // multiplication sign.
            ++i;
            const unsigned char ch2 = static_cast<unsigned char>(osName[i]);
            if (ch2 <= 0x9E && ch2 != 0x97)
                osName[i] = static_cast<char>(ch2 + 0x20);
        }
    }
    return osName;
}

/************************************************************************/
/*                          GetDefaultValue()                           */
/*                                                                      */
/*      Default value as expected by the server: text without quotes.   */
/************************************************************************/

static std::string GetDefaultValue(const OGRFieldDefn &oField)
{
    const char *pszDefault = oField.GetDefault();
    if (pszDefault == nullptr || oField.IsDefaultDriverSpecific())
        return std::string();

    CPLString osDefault(pszDefault);
    if (STARTS_WITH_CI(pszDefault, "CURRENT_"))
    {
        CPLError(CE_Warning, CPLE_NotSupported,
                 "Default value %s of field %s is not supported, and is "
                 "ignored",
                 pszDefault, oField.GetNameRef());
        return std::string();
    }
    if (osDefault.size() >= 2 && osDefault.front() == '\'' &&
        osDefault.back() == '\'')
    {
        osDefault = osDefault.substr(1, osDefault.size() - 2);
        osDefault.replaceAll("''", "'");
    }
    if (oField.GetSubType() == OFSTBoolean)
        return CPLTestBool(osDefault) ? "true" : "false";
    return osDefault;
}

/************************************************************************/
/*                        GetColumnDefinition()                         */
/************************************************************************/

static CPLJSONObject GetColumnDefinition(const OGRFieldDefn &oField)
{
    CPLJSONObject oColumn;
    oColumn.Add("name", oField.GetNameRef());
    oColumn.Add("type", OGRAmigoCloudTableLayer::GetAmigoCloudType(oField));
    oColumn.Add("nullable", CPL_TO_BOOL(oField.IsNullable()));
    const std::string osDefault = GetDefaultValue(oField);
    if (!osDefault.empty())
        oColumn.Add("default", osDefault);
    oColumn.Add("visible", true);
    return oColumn;
}

/************************************************************************/
/*                             AddColumn()                              */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::AddColumn(const OGRFieldDefn &oField)
{
    // Send the queued features first, to keep the order of the changes
    if (SyncToDisk() != OGRERR_NONE)
        return OGRERR_FAILURE;

    const std::string osColumn(oField.GetNameRef());
    const std::string osURL = std::string(poDS->GetAPIURL()) + "/projects/" +
                              poDS->GetProjectId() + "/datasets/" +
                              osDatasetId.c_str();

    OGRAmigoCloudDataSource::Change sChange;
    sChange.osMarker = '"' + osColumn + '"';
    sChange.nLastFailedId = poDS->GetLastFailedChangesetId();
    sChange.oIsDone = [this, &osURL, &osColumn]()
    {
        json_object *poReply = poDS->RunGET((osURL + "/schema").c_str());
        json_object *poSchema =
            poReply ? CPL_json_object_object_get(poReply, "schema") : nullptr;
        bool bFound = false;
        if (poSchema != nullptr &&
            json_object_get_type(poSchema) == json_type_array)
        {
            const auto nColumns = json_object_array_length(poSchema);
            for (auto i = decltype(nColumns){0}; i < nColumns; ++i)
            {
                const char *pszName =
                    json_object_get_string(CPL_json_object_object_get(
                        json_object_array_get_idx(poSchema, i), "name"));
                if (pszName != nullptr && osColumn == pszName)
                    bFound = true;
            }
        }
        json_object_put(poReply);
        return bFound;
    };

    CPLJSONObject oData;
    oData.Add("new", GetColumnDefinition(oField));
    CPLJSONArray oDataArray;
    oDataArray.Add(oData);
    CPLJSONObject oChange;
    oChange.Add("type", "DDL");
    oChange.Add("entity", osTableName);
    oChange.AddNull("parent");
    oChange.Add("action", "ADD COLUMN");
    oChange.Add("data", oDataArray);
    // The change is sent as text
    CPLJSONObject oRequest;
    oRequest.Add("change", oChange.Format(CPLJSONObject::PrettyFormat::Plain));

    json_object *poObj = poDS->RunPOST(
        (osURL + "/submit_change").c_str(),
        oRequest.Format(CPLJSONObject::PrettyFormat::Plain).c_str());
    const char *pszJobId =
        poObj != nullptr
            ? json_object_get_string(CPL_json_object_object_get(poObj, "job"))
            : nullptr;
    const bool bOK = pszJobId != nullptr && poDS->WaitForJob(pszJobId, sChange);
    json_object_put(poObj);
    return bOK ? OGRERR_NONE : OGRERR_FAILURE;
}

/************************************************************************/
/*                            CreateField()                             */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::CreateField(const OGRFieldDefn *poFieldIn,
                                            CPL_UNUSED int bApproxOK)
{
    GetLayerDefn();

    if (!poDS->IsReadWrite())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return OGRERR_FAILURE;
    }

    OGRFieldDefn oField(poFieldIn);
    oField.SetName(LaunderFieldName(oField.GetNameRef()));
    /* -------------------------------------------------------------------- */
    /*      Create the new field.                                           */
    /* -------------------------------------------------------------------- */

    if (poFeatureDefn->GetFieldIndex(oField.GetNameRef()) >= 0 ||
        poFeatureDefn->GetGeomFieldIndex(oField.GetNameRef()) >= 0)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "There is already a field named %s", oField.GetNameRef());
        return OGRERR_FAILURE;
    }

    if (GetAmigoCloudType(oField).empty())
        return OGRERR_FAILURE;

    if (!bDeferredCreation && AddColumn(oField) != OGRERR_NONE)
        return OGRERR_FAILURE;

    poFeatureDefn->AddFieldDefn(&oField);

    return OGRERR_NONE;
}

/************************************************************************/
/*                           ICreateFeature()                           */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::ICreateFeature(OGRFeature *poFeature)

{
    if (bDeferredCreation)
    {
        if (RunDeferredCreationIfNecessary() != OGRERR_NONE)
            return OGRERR_FAILURE;
    }

    GetLayerDefn();

    if (!poDS->IsReadWrite())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return OGRERR_FAILURE;
    }

    std::stringstream record;

    record << "{\"new\":{";

    int counter = 0;

    // Add geometry field
    for (int i = 0; i < poFeatureDefn->GetGeomFieldCount(); i++)
    {
        const OGRGeometry *poGeom = poFeature->GetGeomFieldRef(i);
        if (poGeom == nullptr)
            continue;

        if (counter > 0)
            record << ",";

        record << "\""
               << OGRAMIGOCLOUDJsonEncode(
                      poFeatureDefn->GetGeomFieldDefn(i)->GetNameRef())
               << "\":";

        const std::string osEWKB =
            GeometryToEWKB(poGeom, poFeatureDefn->GetGeomFieldDefn(i));
        if (osEWKB.empty())
            return OGRERR_UNSUPPORTED_GEOMETRY_TYPE;
        record << "\"" << osEWKB << "\"";

        counter++;
    }

    std::string amigo_id_value;

    // Add non-geometry field
    for (int i = 0; i < poFeatureDefn->GetFieldCount(); i++)
    {
        std::string name = poFeatureDefn->GetFieldDefn(i)->GetNameRef();
        std::string value = GetFieldAsText(poFeature, i);

        if (name == "amigo_id")
        {
            amigo_id_value = std::move(value);
            continue;
        }
        if (!poFeature->IsFieldSet(i))
            continue;

        if (counter > 0)
            record << ",";

        record << OGRAMIGOCLOUDEscapeIdentifier(name.c_str()) << ":";

        if (!poFeature->IsFieldNull(i))
        {
            OGRFieldType eType = poFeatureDefn->GetFieldDefn(i)->GetType();
            if (eType == OFTString || eType == OFTDateTime ||
                eType == OFTDate || eType == OFTTime)
            {
                record << "\"" << OGRAMIGOCLOUDJsonEncode(value) << "\"";
            }
            else if (poFeatureDefn->GetFieldDefn(i)->GetSubType() ==
                     OFSTBoolean)
            {
                record << (poFeature->GetFieldAsInteger(i) ? "true" : "false");
            }
            else if (eType == OFTReal)
            {
                const double dfValue = poFeature->GetFieldAsDouble(i);
                const char *pszQuote = std::isfinite(dfValue) ? "" : "\"";
                record << pszQuote << FormatReal(dfValue) << pszQuote;
            }
            else
                record << OGRAMIGOCLOUDJsonEncode(value);
        }
        else
            record << "null";

        counter++;
    }

    record << "},";

    if (amigo_id_value.empty())
    {
        amigo_id_value = GenerateAmigoId();
    }
    else if (!OGRAMIGOCLOUDIsValidAmigoId(amigo_id_value))
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Invalid amigo_id '%s'. 32 lowercase hexadecimal characters "
                 "are expected.",
                 amigo_id_value.c_str());
        return OGRERR_FAILURE;
    }
    record << "\"amigo_id\":\"" << amigo_id_value << "\"}";

    if (vsDeferredInsertChangesets.empty())
        osFirstDeferredAmigoId = amigo_id_value;
    vsDeferredInsertChangesets.push_back(record.str());
    nDeferredSize += vsDeferredInsertChangesets.back().size();

    poFeature->SetFID(RegisterAmigoId(amigo_id_value));

    return nDeferredSize >= nMaxChunkSize ? FlushDeferredInsert() : OGRERR_NONE;
}

/************************************************************************/
/*                         RunUpdateOrDelete()                          */
/*                                                                      */
/*      Run a statement that changes one row, and check that it did.    */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::RunUpdateOrDelete(const char *pszSQL)
{
    json_object *poObj = poDS->RunSQL(pszSQL);
    if (poObj == nullptr)
        return OGRERR_FAILURE;

    OGRErr eRet = OGRERR_FAILURE;
    json_object *poCount = CPL_json_object_object_get(poObj, "count");
    if (poCount != nullptr && json_object_get_type(poCount) == json_type_int)
    {
        eRet = json_object_get_int64(poCount) > 0 ? OGRERR_NONE
                                                  : OGRERR_NON_EXISTING_FEATURE;
    }
    json_object_put(poObj);
    return eRet;
}

/************************************************************************/
/*                            ISetFeature()                             */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::ISetFeature(OGRFeature *poFeature)

{
    GetLayerDefn();
    std::vector<int> anFields(poFeatureDefn->GetFieldCount());
    std::iota(anFields.begin(), anFields.end(), 0);
    std::vector<int> anGeomFields;
    for (int i = 0; i < poFeatureDefn->GetGeomFieldCount(); i++)
    {
        // Do not erase a geometry only because it has not been read
        if (!poFeatureDefn->GetGeomFieldDefn(i)->IsIgnored() ||
            poFeature->GetGeomFieldRef(i) != nullptr)
            anGeomFields.push_back(i);
    }
    return IUpdateFeature(
        poFeature, static_cast<int>(anFields.size()), anFields.data(),
        static_cast<int>(anGeomFields.size()), anGeomFields.data(), false);
}

/************************************************************************/
/*                           IUpdateFeature()                           */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::IUpdateFeature(
    OGRFeature *poFeature, int nUpdatedFieldsCount,
    const int *panUpdatedFieldsIdx, int nUpdatedGeomFieldsCount,
    const int *panUpdatedGeomFieldsIdx, bool /* bUpdateStyleString */)

{
    if (SyncToDisk() != OGRERR_NONE)
        return OGRERR_FAILURE;

    GetLayerDefn();

    if (!poDS->IsReadWrite())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return OGRERR_FAILURE;
    }

    if (poFeature->GetFID() == OGRNullFID)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "FID required on features given to SetFeature() or "
                 "UpdateFeature().");
        return OGRERR_FAILURE;
    }

    const std::string osAmigoId = GetAmigoId(poFeature->GetFID());
    if (osAmigoId.empty())
        return OGRERR_NON_EXISTING_FEATURE;

    CPLString osSQL;
    osSQL.Printf("UPDATE %s SET ",
                 OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str());
    bool bMustComma = false;
    for (int iField = 0; iField < nUpdatedFieldsCount; iField++)
    {
        const int i = panUpdatedFieldsIdx[iField];
        // amigo_id identifies the row and cannot be changed
        if (!poFeature->IsFieldSet(i) ||
            osFIDColName == poFeatureDefn->GetFieldDefn(i)->GetNameRef())
            continue;

        if (bMustComma)
            osSQL += ", ";
        else
            bMustComma = true;

        osSQL += OGRAMIGOCLOUDEscapeIdentifier(
            poFeatureDefn->GetFieldDefn(i)->GetNameRef());
        osSQL += " = ";

        if (poFeature->IsFieldNull(i))
        {
            osSQL += "NULL";
        }
        else
        {
            OGRFieldType eType = poFeatureDefn->GetFieldDefn(i)->GetType();
            if (eType == OFTString || eType == OFTDateTime ||
                eType == OFTDate || eType == OFTTime)
            {
                osSQL += "'";
                osSQL += OGRAMIGOCLOUDEscapeLiteral(
                    GetFieldAsText(poFeature, i).c_str());
                osSQL += "'";
            }
            else if ((eType == OFTInteger || eType == OFTInteger64) &&
                     poFeatureDefn->GetFieldDefn(i)->GetSubType() ==
                         OFSTBoolean)
            {
                osSQL += poFeature->GetFieldAsInteger(i) ? "'t'" : "'f'";
            }
            else if (eType == OFTReal)
            {
                const double dfValue = poFeature->GetFieldAsDouble(i);
                const char *pszQuote = std::isfinite(dfValue) ? "" : "'";
                osSQL += pszQuote + FormatReal(dfValue) + pszQuote;
            }
            else
                osSQL += poFeature->GetFieldAsString(i);
        }
    }

    for (int iField = 0; iField < nUpdatedGeomFieldsCount; iField++)
    {
        const int i = panUpdatedGeomFieldsIdx[iField];
        if (bMustComma)
            osSQL += ", ";
        else
            bMustComma = true;

        osSQL += OGRAMIGOCLOUDEscapeIdentifier(
            poFeatureDefn->GetGeomFieldDefn(i)->GetNameRef());
        osSQL += " = ";

        OGRGeometry *poGeom = poFeature->GetGeomFieldRef(i);
        if (poGeom == nullptr)
        {
            osSQL += "NULL";
        }
        else
        {
            const std::string osEWKB =
                GeometryToEWKB(poGeom, poFeatureDefn->GetGeomFieldDefn(i));
            if (osEWKB.empty())
                return OGRERR_UNSUPPORTED_GEOMETRY_TYPE;
            osSQL += "'" + osEWKB + "'";
        }
    }

    if (!bMustComma)  // nothing to do
        return OGRERR_NONE;

    osSQL += CPLSPrintf(" WHERE %s = '%s'",
                        OGRAMIGOCLOUDEscapeIdentifier(osFIDColName).c_str(),
                        OGRAMIGOCLOUDEscapeLiteral(osAmigoId.c_str()).c_str());

    return RunUpdateOrDelete(osSQL);
}

/************************************************************************/
/*                           DeleteFeature()                            */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::DeleteFeature(GIntBig nFID)

{
    if (SyncToDisk() != OGRERR_NONE)
        return OGRERR_FAILURE;

    GetLayerDefn();

    if (!poDS->IsReadWrite())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return OGRERR_FAILURE;
    }

    if (osFIDColName.empty())
        return OGRERR_FAILURE;

    const std::string osAmigoId = GetAmigoId(nFID);
    if (osAmigoId.empty())
        return OGRERR_NON_EXISTING_FEATURE;

    CPLString osSQL;
    osSQL.Printf("DELETE FROM %s WHERE %s = '%s'",
                 OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str(),
                 OGRAMIGOCLOUDEscapeIdentifier(osFIDColName).c_str(),
                 OGRAMIGOCLOUDEscapeLiteral(osAmigoId.c_str()).c_str());

    return RunUpdateOrDelete(osSQL);
}

/************************************************************************/
/*                             GetSRS_SQL()                             */
/************************************************************************/

CPLString OGRAmigoCloudTableLayer::GetSRS_SQL(const char *pszGeomCol)
{
    CPLString osSQL;

    osSQL.Printf("SELECT srid, srtext FROM spatial_ref_sys WHERE srid IN "
                 "(SELECT Find_SRID('%s', '%s', '%s'))",
                 OGRAMIGOCLOUDEscapeLiteral(poDS->GetCurrentSchema()).c_str(),
                 OGRAMIGOCLOUDEscapeLiteral(osTableName).c_str(),
                 OGRAMIGOCLOUDEscapeLiteral(pszGeomCol).c_str());

    return osSQL;
}

/************************************************************************/
/*                          GetIntersectsSQL()                          */
/*                                                                      */
/*      Test of the shape of the spatial filter. Return an empty string */
/*      if the server cannot do it.                                     */
/************************************************************************/

std::string OGRAmigoCloudTableLayer::GetIntersectsSQL() const
{
    if (bIntersectsRefused ||
        wkbFlatten(m_poFilterGeom->getGeometryType()) == wkbGeometryCollection)
        return std::string();

    {
        // Also excludes rectangles without an area
        CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
        if (!m_poFilterGeom->IsValid())
            return std::string();
    }

    const auto poGeomFieldDefn =
        cpl::down_cast<const OGRAmigoCloudGeomFieldDefn *>(
            poFeatureDefn->GetGeomFieldDefn(m_iGeomFieldFilter));
    char *pszEWKB = OGRGeometryToHexEWKB(
        m_poFilterGeom, poGeomFieldDefn->nSRID ? poGeomFieldDefn->nSRID : 4326,
        2, 2);
    const std::string osSQL =
        "ST_Intersects(" +
        OGRAMIGOCLOUDEscapeIdentifier(poGeomFieldDefn->GetNameRef()) + ", '" +
        pszEWKB + "'::geometry)";
    CPLFree(pszEWKB);
    return osSQL;
}

/************************************************************************/
/*                             BuildWhere()                             */
/*                                                                      */
/*      Build the WHERE statement appropriate to the current set of     */
/*      criteria (spatial and attribute queries).                       */
/************************************************************************/

void OGRAmigoCloudTableLayer::BuildWhere()

{
    osWHERE = "";
    bWhereHasIntersects = false;
    std::string osIntersects;

    if (m_poFilterGeom != nullptr && m_iGeomFieldFilter >= 0 &&
        m_iGeomFieldFilter < poFeatureDefn->GetGeomFieldCount())
    {
        OGREnvelope sEnvelope;

        m_poFilterGeom->getEnvelope(&sEnvelope);

        CPLString osGeomColumn(
            poFeatureDefn->GetGeomFieldDefn(m_iGeomFieldFilter)->GetNameRef());

        char szBox3D_1[128];
        char szBox3D_2[128];
        char *pszComma = nullptr;

        CPLsnprintf(szBox3D_1, sizeof(szBox3D_1), "%.17g %.17g", sEnvelope.MinX,
                    sEnvelope.MinY);
        while ((pszComma = strchr(szBox3D_1, ',')) != nullptr)
            *pszComma = '.';
        CPLsnprintf(szBox3D_2, sizeof(szBox3D_2), "%.17g %.17g", sEnvelope.MaxX,
                    sEnvelope.MaxY);
        while ((pszComma = strchr(szBox3D_2, ',')) != nullptr)
            *pszComma = '.';
        osWHERE.Printf("(%s && 'BOX3D(%s, %s)'::box3d)",
                       OGRAMIGOCLOUDEscapeIdentifier(osGeomColumn).c_str(),
                       szBox3D_1, szBox3D_2);
        osIntersects = GetIntersectsSQL();
    }

    if (!osQuery.empty())
    {
        if (!osWHERE.empty())
            osWHERE += " AND ";
        osWHERE += osQuery;
    }

    if (!osIntersects.empty())
    {
        osIntersects = " AND " + osIntersects;
        if (GetEscapedSize(osWHERE) + GetEscapedSize(osIntersects) <=
            nMaxEscapedSize)
        {
            osWHERE += osIntersects;
            bWhereHasIntersects = true;
        }
    }

    if (osFIDColName.empty())
    {
        osBaseSQL = osSELECTWithoutWHERE;
        if (!osWHERE.empty())
        {
            osBaseSQL += " WHERE ";
            osBaseSQL += osWHERE;
        }
    }
}

/************************************************************************/
/*                             GetFeature()                             */
/************************************************************************/

OGRFeature *OGRAmigoCloudTableLayer::GetFeature(GIntBig nFeatureId)
{

    if (bDeferredCreation && RunDeferredCreationIfNecessary() != OGRERR_NONE)
        return nullptr;
    FlushDeferredInsert();

    GetLayerDefn();

    const std::string osAmigoId = GetAmigoId(nFeatureId);
    if (osAmigoId.empty())
        return nullptr;

    json_object *poObj =
        poDS->RunSQL((osSELECTWithoutWHERE + " WHERE " +
                      OGRAMIGOCLOUDEscapeIdentifier(osFIDColName) + " = '" +
                      OGRAMIGOCLOUDEscapeLiteral(osAmigoId.c_str()) + "'")
                         .c_str());
    json_object *poRowObj = OGRAMIGOCLOUDGetSingleRow(poObj);
    OGRFeature *poFeature =
        poRowObj != nullptr ? BuildFeature(poRowObj) : nullptr;
    json_object_put(poObj);
    return poFeature;
}

/************************************************************************/
/*                          CanCountOnServer()                          */
/*                                                                      */
/*      If the server only tests the bounding boxes, the result is the  */
/*      same as when reading only for points in a rectangle.            */
/************************************************************************/

bool OGRAmigoCloudTableLayer::CanCountOnServer() const
{
    return m_poFilterGeom == nullptr || bWhereHasIntersects ||
           (m_bFilterIsEnvelope &&
            m_iGeomFieldFilter < poFeatureDefn->GetGeomFieldCount() &&
            wkbFlatten(poFeatureDefn->GetGeomFieldDefn(m_iGeomFieldFilter)
                           ->GetType()) == wkbPoint);
}

/************************************************************************/
/*                          GetFeatureCount()                           */
/************************************************************************/

GIntBig OGRAmigoCloudTableLayer::GetFeatureCount(int bForce)
{

    if (bDeferredCreation && RunDeferredCreationIfNecessary() != OGRERR_NONE)
        return 0;
    FlushDeferredInsert();

    GetLayerDefn();

    if (!CanCountOnServer())
        return OGRAmigoCloudLayer::GetFeatureCount(bForce);

    CPLString osSQL(
        CPLSPrintf("SELECT COUNT(*) FROM %s",
                   OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str()));
    if (!osWHERE.empty())
    {
        osSQL += " WHERE ";
        osSQL += osWHERE;
    }

    const bool bCanTryAgain = bWhereHasIntersects;
    json_object *poObj = RunFilteredSQL(osSQL);
    if (poObj == nullptr && bCanTryAgain)
        return GetFeatureCount(bForce);
    json_object *poRowObj = OGRAMIGOCLOUDGetSingleRow(poObj);
    if (poRowObj == nullptr)
    {
        if (poObj != nullptr)
            json_object_put(poObj);
        return OGRAmigoCloudLayer::GetFeatureCount(bForce);
    }

    json_object *poCount = CPL_json_object_object_get(poRowObj, "count");
    if (poCount == nullptr || json_object_get_type(poCount) != json_type_int)
    {
        json_object_put(poObj);
        return OGRAmigoCloudLayer::GetFeatureCount(bForce);
    }

    GIntBig nRet = (GIntBig)json_object_get_int64(poCount);

    json_object_put(poObj);

    return nRet;
}

/************************************************************************/
/*                            IGetExtent()                              */
/*                                                                      */
/*      For PostGIS use internal Extend(geometry) function              */
/*      in other cases we use standard OGRLayer::GetExtent()            */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::IGetExtent(int iGeomField,
                                           OGREnvelope *psExtent, bool bForce)
{
    CPLString osSQL;

    if (bDeferredCreation && RunDeferredCreationIfNecessary() != OGRERR_NONE)
        return OGRERR_FAILURE;
    FlushDeferredInsert();

    OGRGeomFieldDefn *poGeomFieldDefn =
        poFeatureDefn->GetGeomFieldDefn(iGeomField);

    /* Do not take the spatial filter into account */
    osSQL.Printf(
        "SELECT ST_Extent(%s) FROM %s",
        OGRAMIGOCLOUDEscapeIdentifier(poGeomFieldDefn->GetNameRef()).c_str(),
        OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str());

    json_object *poObj = poDS->RunSQL(osSQL);
    json_object *poRowObj = OGRAMIGOCLOUDGetSingleRow(poObj);
    if (poRowObj != nullptr)
    {
        json_object *poExtent =
            CPL_json_object_object_get(poRowObj, "st_extent");
        if (poExtent != nullptr &&
            json_object_get_type(poExtent) == json_type_string)
        {
            const char *pszBox = json_object_get_string(poExtent);
            const char *ptr, *ptrEndParenthesis;
            char szVals[64 * 6 + 6];

            ptr = strchr(pszBox, '(');
            if (ptr)
                ptr++;
            if (ptr == nullptr ||
                (ptrEndParenthesis = strchr(ptr, ')')) == nullptr ||
                ptrEndParenthesis - ptr > (int)(sizeof(szVals) - 1))
            {
                CPLError(CE_Failure, CPLE_IllegalArg,
                         "Bad extent representation: '%s'", pszBox);

                json_object_put(poObj);
                return OGRERR_FAILURE;
            }

            strncpy(szVals, ptr, ptrEndParenthesis - ptr);
            szVals[ptrEndParenthesis - ptr] = '\0';

            char **papszTokens =
                CSLTokenizeString2(szVals, " ,", CSLT_HONOURSTRINGS);
            int nTokenCnt = 4;

            if (CSLCount(papszTokens) != nTokenCnt)
            {
                CPLError(CE_Failure, CPLE_IllegalArg,
                         "Bad extent representation: '%s'", pszBox);
                CSLDestroy(papszTokens);

                json_object_put(poObj);
                return OGRERR_FAILURE;
            }

            // Take X,Y coords
            // For PostGIS ver >= 1.0.0 -> Tokens: X1 Y1 X2 Y2 (nTokenCnt = 4)
            // For PostGIS ver < 1.0.0 -> Tokens: X1 Y1 Z1 X2 Y2 Z2 (nTokenCnt =
            // 6)
            // =>   X2 index calculated as nTokenCnt/2
            //      Y2 index calculated as nTokenCnt/2+1

            psExtent->MinX = CPLAtof(papszTokens[0]);
            psExtent->MinY = CPLAtof(papszTokens[1]);
            psExtent->MaxX = CPLAtof(papszTokens[nTokenCnt / 2]);
            psExtent->MaxY = CPLAtof(papszTokens[nTokenCnt / 2 + 1]);

            CSLDestroy(papszTokens);

            json_object_put(poObj);
            return OGRERR_NONE;
        }
    }

    if (poObj != nullptr)
        json_object_put(poObj);

    return OGRLayer::IGetExtent(iGeomField, psExtent, bForce);
}

/************************************************************************/
/*                           TestCapability()                           */
/************************************************************************/

bool OGRAmigoCloudTableLayer::TestCapability(const char *pszCap) const

{
    if (EQUAL(pszCap, OLCFastFeatureCount))
    {
        GetLayerDefn();
        return CanCountOnServer();
    }
    if (EQUAL(pszCap, OLCFastGetExtent) || EQUAL(pszCap, OLCIgnoreFields))
        return TRUE;
    if (EQUAL(pszCap, OLCRandomRead))
    {
        GetLayerDefn();
        return !osFIDColName.empty();
    }

    if (EQUAL(pszCap, OLCSequentialWrite) || EQUAL(pszCap, OLCRandomWrite) ||
        EQUAL(pszCap, OLCUpdateFeature) || EQUAL(pszCap, OLCCreateField) ||
        EQUAL(pszCap, OLCDeleteFeature) || EQUAL(pszCap, ODsCCreateLayer) ||
        EQUAL(pszCap, ODsCDeleteLayer))
    {
        return poDS->IsReadWrite();
    }

    return OGRAmigoCloudLayer::TestCapability(pszCap);
}

/************************************************************************/
/*                        SetDeferredCreation()                         */
/************************************************************************/

void OGRAmigoCloudTableLayer::SetDeferredCreation(OGRwkbGeometryType eGType,
                                                  OGRSpatialReference *poSRS,
                                                  int bGeomNullable)
{
    bDeferredCreation = TRUE;
    nNextFID = 1;
    CPLAssert(poFeatureDefn == nullptr);
    poFeatureDefn = new OGRFeatureDefn(osTableName);
    poFeatureDefn->Reference();
    poFeatureDefn->SetGeomType(wkbNone);
    if (eGType == wkbPolygon)
        eGType = wkbMultiPolygon;
    else if (eGType == wkbPolygon25D)
        eGType = wkbMultiPolygon25D;
    if (eGType != wkbNone)
    {
        auto poFieldDefn = std::make_unique<OGRAmigoCloudGeomFieldDefn>(
            "wkb_geometry", eGType);
        poFieldDefn->SetNullable(bGeomNullable);
        if (poSRS != nullptr)
        {
            poFieldDefn->nSRID = poDS->FetchSRSId(poSRS);
            poFieldDefn->SetSpatialRef(poSRS);
        }
        poFeatureDefn->AddGeomFieldDefn(std::move(poFieldDefn));
    }
}

CPLString OGRAmigoCloudTableLayer::GetAmigoCloudType(const OGRFieldDefn &oField)
{
    char szFieldType[256];

    /* -------------------------------------------------------------------- */
    /*      AmigoCloud supported types.                                   */
    /* -------------------------------------------------------------------- */
    if (oField.GetType() == OFTInteger)
    {
        strcpy(szFieldType,
               oField.GetSubType() == OFSTBoolean ? "boolean" : "integer");
    }
    else if (oField.GetType() == OFTInteger64)
    {
        strcpy(szFieldType, "bigint");
    }
    else if (oField.GetType() == OFTReal)
    {
        strcpy(szFieldType, "float");
    }
    else if (oField.GetType() == OFTString)
    {
        strcpy(szFieldType, "string");
    }
    else if (oField.GetType() == OFTDate)
    {
        strcpy(szFieldType, "date");
    }
    else if (oField.GetType() == OFTTime)
    {
        strcpy(szFieldType, "time");
    }
    else if (oField.GetType() == OFTDateTime)
    {
        strcpy(szFieldType, "datetime");
    }
    else
    {
        CPLError(CE_Failure, CPLE_NotSupported,
                 "Can't create field %s with type %s on AmigoCloud layers.",
                 oField.GetNameRef(),
                 OGRFieldDefn::GetFieldTypeName(oField.GetType()));
        strcpy(szFieldType, "");
    }

    return szFieldType;
}

bool OGRAmigoCloudTableLayer::IsDatasetExists()
{
    std::stringstream url;
    url << std::string(poDS->GetAPIURL())
        << "/users/0/projects/" + std::string(poDS->GetProjectId()) +
               "/datasets/" + osDatasetId;

    // A new dataset is not found at first
    CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
    json_object *result = poDS->RunGET(url.str().c_str());
    if (result != nullptr)
    {
        int type = json_object_get_type(result);
        if (type == json_type_object)
        {
            json_object *poId = CPL_json_object_object_get(result, "id");
            if (poId != nullptr)
            {
                json_object_put(result);
                return true;
            }
        }
        json_object_put(result);
    }

    return false;
}

/************************************************************************/
/*                   RunDeferredCreationIfNecessary()                   */
/************************************************************************/

OGRErr OGRAmigoCloudTableLayer::RunDeferredCreationIfNecessary()
{
    if (!bDeferredCreation)
        return OGRERR_NONE;
    if (bCreationFailed)
    {
        CPLError(CE_Failure, CPLE_AppDefined, "Dataset %s could not be created",
                 osName.c_str());
        return OGRERR_FAILURE;
    }
    bCreationFailed = true;  // until the end of this function
    CPLJSONArray oSchema;
    OGRwkbGeometryType eGType = GetGeomType();
    if (eGType != wkbNone)
    {
        CPLString osGeomType = OGRToOGCGeomType(eGType);
        if (wkbHasZ(eGType))
            osGeomType += "Z";

        const OGRGeomFieldDefn *poFieldDefn =
            poFeatureDefn->GetGeomFieldDefn(0);

        CPLJSONObject oColumn;
        oColumn.Add("name", poFieldDefn->GetNameRef());
        oColumn.Add("type", "geometry");
        oColumn.Add("geometry_type", osGeomType);
        oColumn.Add("nullable", CPL_TO_BOOL(poFieldDefn->IsNullable()));
        oColumn.Add("visible", true);
        oSchema.Add(oColumn);
    }

    for (int i = 0; i < poFeatureDefn->GetFieldCount(); i++)
    {
        const OGRFieldDefn *poFieldDefn = poFeatureDefn->GetFieldDefn(i);
        if (strcmp(poFieldDefn->GetNameRef(), osFIDColName) != 0)
        {
            oSchema.Add(GetColumnDefinition(*poFieldDefn));
        }
    }

    // The schema is sent as text
    CPLJSONObject oRequest;
    oRequest.Add("name", osDatasetId);
    oRequest.Add("schema", oSchema.Format(CPLJSONObject::PrettyFormat::Plain));

    std::stringstream url;
    url << std::string(poDS->GetAPIURL())
        << "/users/0/projects/" + std::string(poDS->GetProjectId()) +
               "/datasets/create";

    json_object *result = poDS->RunPOST(
        url.str().c_str(),
        oRequest.Format(CPLJSONObject::PrettyFormat::Plain).c_str());
    if (result != nullptr)
    {
        if (json_object_get_type(result) == json_type_object)
        {
            json_object *poName = CPL_json_object_object_get(result, "name");
            if (poName != nullptr)
            {
                osName = json_object_get_string(poName);
            }

            json_object *poId = CPL_json_object_object_get(result, "id");
            if (poId != nullptr)
            {
                osTableName =
                    CPLString("dataset_") + json_object_to_json_string(poId);
                osDatasetId = json_object_to_json_string(poId);
                json_object_put(result);

                const double dfTimeout = poDS->GetJobTimeout();
                double dfWaited = 0;
                double dfDelay = 0.25;
                while (!IsDatasetExists())
                {
                    if (dfWaited >= dfTimeout)
                    {
                        CPLError(CE_Failure, CPLE_AppDefined,
                                 "Dataset %s is still not available after %.0f "
                                 "seconds",
                                 osDatasetId.c_str(), dfTimeout);
                        return OGRERR_FAILURE;
                    }
                    CPLSleep(dfDelay);
                    dfWaited += dfDelay;
                    dfDelay = std::min(2 * dfDelay, 5.0);
                }
                osBaseSQL.Printf(
                    "SELECT * FROM %s",
                    OGRAMIGOCLOUDEscapeIdentifier(osTableName).c_str());
                osSELECTWithoutWHERE = osBaseSQL;
                bDeferredCreation = FALSE;
                bCreationFailed = false;
                return OGRERR_NONE;
            }
        }
    }
    json_object_put(result);
    return OGRERR_FAILURE;
}
