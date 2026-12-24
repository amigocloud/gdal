/******************************************************************************
 *
 * Project:  AmigoCloud Translator
 * Purpose:  Implements OGRAmigoCloudDataSource class
 * Author:   Victor Chernetsky, <victor at amigocloud dot com>
 *
 ******************************************************************************
 * Copyright (c) 2015, Victor Chernetsky, <victor at amigocloud dot com>
 *
 * SPDX-License-Identifier: MIT
 ****************************************************************************/

#include "cpl_error_internal.h"
#include "cpl_multiproc.h"  // CPLSleep()

#include "ogr_amigocloud.h"
#include "ogr_pgdump.h"
#include "ogrlibjsonutils.h"
#include <algorithm>
#include <sstream>

CPLString OGRAMIGOCLOUDGetOptionValue(const char *pszFilename,
                                      const char *pszOptionName);

/************************************************************************/
/*                      OGRAmigoCloudDataSource()                       */
/************************************************************************/

OGRAmigoCloudDataSource::OGRAmigoCloudDataSource()
    : pszProjectId(nullptr), papoLayers(nullptr), nLayers(0), bReadWrite(false),
      bMustCleanPersistent(false), bHasOGRMetadataFunction(-1)
{
}

/************************************************************************/
/*                      ~OGRAmigoCloudDataSource()                      */
/************************************************************************/

OGRAmigoCloudDataSource::~OGRAmigoCloudDataSource()

{
    OGRAmigoCloudDataSource::Close();

    for (int i = 0; i < nLayers; i++)
        delete papoLayers[i];
    CPLFree(papoLayers);

    if (bMustCleanPersistent)
    {
        char **papszOptions = nullptr;
        papszOptions = CSLSetNameValue(papszOptions, "CLOSE_PERSISTENT",
                                       CPLSPrintf("AMIGOCLOUD:%p", this));
        papszOptions = CSLAddString(papszOptions, GetUserAgentOption().c_str());
        CPLHTTPDestroyResult(CPLHTTPFetch(GetAPIURL(), papszOptions));
        CSLDestroy(papszOptions);
    }

    CPLFree(pszProjectId);
}

/************************************************************************/
/*                               Close()                                */
/************************************************************************/

CPLErr OGRAmigoCloudDataSource::Close(GDALProgressFunc, void *)
{
    CPLErr eErr = CE_None;
    if (nOpenFlags != OPEN_FLAGS_CLOSED)
    {
        // Calls SyncToDisk() on each layer
        if (FlushCache(true) != CE_None)
            eErr = CE_Failure;
        if (GDALDataset::Close() != CE_None)
            eErr = CE_Failure;
    }
    return eErr;
}

std::string OGRAmigoCloudDataSource::GetUserAgentOption()
{
    std::stringstream userAgent;
    userAgent << "USERAGENT=gdal/AmigoCloud build:"
              << GDALVersionInfo("RELEASE_NAME");
    return userAgent.str();
}

/************************************************************************/
/*                           TestCapability()                           */
/************************************************************************/

bool OGRAmigoCloudDataSource::TestCapability(const char *pszCap) const

{
    if (bReadWrite && EQUAL(pszCap, ODsCCreateLayer))
        return TRUE;
    else if (bReadWrite && EQUAL(pszCap, ODsCDeleteLayer))
        return TRUE;
    else if (EQUAL(pszCap, ODsCRandomLayerWrite))
        return bReadWrite;
    else if (EQUAL(pszCap, ODsCZGeometries))
        return TRUE;
    else
        return FALSE;
}

/************************************************************************/
/*                              GetLayer()                              */
/************************************************************************/

const OGRLayer *OGRAmigoCloudDataSource::GetLayer(int iLayer) const
{
    if (iLayer < 0 || iLayer >= nLayers)
        return nullptr;
    else
        return papoLayers[iLayer];
}

/************************************************************************/
/*                           GetLayerByName()                           */
/************************************************************************/

OGRLayer *OGRAmigoCloudDataSource::GetLayerByName(const char *pszLayerName)
{
    OGRLayer *poLayer = GDALDataset::GetLayerByName(pszLayerName);
    // ogr2ogr looks for a layer with the name of the source layer. Accept any
    // name to append to, or overwrite, the only dataset given with datasets=
    if (poLayer == nullptr && bReadWrite && bOpenedSingleDataset &&
        nLayers == 1)
        return papoLayers[0];
    return poLayer;
}

/************************************************************************/
/*                    OGRAMIGOCLOUDGetOptionValue()                     */
/************************************************************************/

CPLString OGRAMIGOCLOUDGetOptionValue(const char *pszFilename,
                                      const char *pszOptionName)
{
    CPLString osOptionName(pszOptionName);
    osOptionName += "=";
    const char *pszOptionValue = strstr(pszFilename, osOptionName);
    if (!pszOptionValue)
        return "";

    CPLString osOptionValue(pszOptionValue + osOptionName.size());
    const char *pszSpace = strchr(osOptionValue.c_str(), ' ');
    if (pszSpace)
        osOptionValue.resize(pszSpace - osOptionValue.c_str());
    return osOptionValue;
}

/************************************************************************/
/*                          ReadDatasetList()                           */
/************************************************************************/

bool OGRAmigoCloudDataSource::ReadDatasetList(
    std::vector<std::pair<std::string, std::string>> &aoDatasets)
{
    while (true)
    {
        json_object *poObj = RunGET(CPLSPrintf(
            "%s/users/0/projects/%s/datasets/"
            "?summary&limit=100&offset=%d",
            GetAPIURL(), GetProjectId(), static_cast<int>(aoDatasets.size())));
        json_object *poResults =
            poObj ? CPL_json_object_object_get(poObj, "results") : nullptr;
        if (poResults == nullptr ||
            json_object_get_type(poResults) != json_type_array)
        {
            json_object_put(poObj);
            return false;
        }
        const auto nResults = json_object_array_length(poResults);
        for (auto i = decltype(nResults){0}; i < nResults; ++i)
        {
            json_object *poDataset = json_object_array_get_idx(poResults, i);
            const char *pszId = json_object_get_string(
                CPL_json_object_object_get(poDataset, "id"));
            const char *pszName = json_object_get_string(
                CPL_json_object_object_get(poDataset, "name"));
            aoDatasets.emplace_back(pszId ? pszId : "", pszName ? pszName : "");
        }
        const bool bLastPage = nResults == 0 || CPL_json_object_object_get(
                                                    poObj, "next") == nullptr;
        json_object_put(poObj);
        if (bLastPage)
            return true;
    }
}

/************************************************************************/
/*                          OpenAllDatasets()                           */
/*                                                                      */
/*      Add a layer for each dataset of the project.                    */
/************************************************************************/

void OGRAmigoCloudDataSource::OpenAllDatasets(bool bPrint)
{
    std::vector<std::pair<std::string, std::string>> aoDatasets;
    {
        // SQL queries do not need the list
        CPLTurnFailureIntoWarningBackuper oFailureIntoWarning;
        if (!ReadDatasetList(aoDatasets))
        {
            CPLError(CE_Warning, CPLE_AppDefined,
                     "Cannot list the datasets of project %s", GetProjectId());
            return;
        }
    }

    if (bPrint)
    {
        CPLprintf("List of available datasets for project id: %s\n",
                  GetProjectId());
        CPLprintf("| id \t | name\n");
        CPLprintf("|--------|-------------------\n");
        for (const auto &[osId, osName] : aoDatasets)
            CPLprintf("| %s\t | %s\n", osId.c_str(), osName.c_str());
    }

    // In update mode, ogr2ogr -overwrite would delete the dataset that has the
    // name of the source layer, so datasets must be given explicitly.
    if (bReadWrite)
        return;

    papoLayers = static_cast<OGRAmigoCloudTableLayer **>(
        CPLRealloc(papoLayers, (nLayers + aoDatasets.size()) *
                                   sizeof(OGRAmigoCloudTableLayer *)));
    for (const auto &[osId, osDatasetName] : aoDatasets)
    {
        if (osId.empty())
            continue;
        // Several datasets can have the same name
        std::string osName(osDatasetName);
        if (osName.empty())
            osName = osId;
        else if (GDALDataset::GetLayerByName(osName.c_str()) != nullptr)
            osName += "_" + osId;
        papoLayers[nLayers++] =
            new OGRAmigoCloudTableLayer(this, osId.c_str(), osName.c_str());
    }
}

/************************************************************************/
/*                                Open()                                */
/************************************************************************/

int OGRAmigoCloudDataSource::Open(const char *pszFilename,
                                  char **papszOpenOptionsIn, int bUpdateIn)

{

    bReadWrite = CPL_TO_BOOL(bUpdateIn);

    pszProjectId = CPLStrdup(pszFilename + strlen("AMIGOCLOUD:"));
    char *pchSpace = strchr(pszProjectId, ' ');
    if (pchSpace)
        *pchSpace = '\0';
    if (pszProjectId[0] == 0)
    {
        CPLError(CE_Failure, CPLE_AppDefined, "Missing project id");
        return FALSE;
    }

    osAPIURL = CSLFetchNameValueDef(
        papszOpenOptionsIn, "AMIGOCLOUD_API_URL",
        CPLGetConfigOption("AMIGOCLOUD_API_URL",
                           "https://app.amigocloud.com/api/v1"));

    osAPIKey =
        CSLFetchNameValueDef(papszOpenOptionsIn, "AMIGOCLOUD_API_KEY", "");
    if (osAPIKey.empty())
    {
        osAPIKey =
            OGRAMIGOCLOUDGetOptionValue(pszFilename, "AMIGOCLOUD_API_KEY");
    }
    if (osAPIKey.empty())
    {
        osAPIKey = CPLGetConfigOption("AMIGOCLOUD_API_KEY", "");
    }
    if (osAPIKey.empty())
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "AMIGOCLOUD_API_KEY is not defined.");
        return FALSE;
    }

    OGRLayer *poSchemaLayer = ExecuteSQLInternal("SELECT current_schema()");
    if (poSchemaLayer)
    {
        OGRFeature *poFeat = poSchemaLayer->GetNextFeature();
        if (poFeat)
        {
            if (poFeat->GetFieldCount() == 1)
            {
                osCurrentSchema = poFeat->GetFieldAsString(0);
            }
            delete poFeat;
        }
        ReleaseResultSet(poSchemaLayer);
    }
    if (osCurrentSchema.empty())
        return FALSE;

    CPLString osDatasets = OGRAMIGOCLOUDGetOptionValue(pszFilename, "datasets");
    if (!osDatasets.empty())
    {
        char **papszTables =
            CSLTokenizeString2(osDatasets, ",", CSLT_ALLOWEMPTYTOKENS);
        for (int i = 0; papszTables && papszTables[i]; i++)
        {
            if (papszTables[i][0] == '\0')
            {
                CPLError(CE_Failure, CPLE_OpenFailed,
                         "Empty dataset ID in datasets=%s. IDs must be "
                         "separated by commas, without spaces.",
                         osDatasets.c_str());
                CSLDestroy(papszTables);
                return FALSE;
            }

            papoLayers = (OGRAmigoCloudTableLayer **)CPLRealloc(
                papoLayers, (nLayers + 1) * sizeof(OGRAmigoCloudTableLayer *));

            papoLayers[nLayers++] =
                new OGRAmigoCloudTableLayer(this, papszTables[i]);
            if (!papoLayers[nLayers - 1]->IsDatasetExists())
            {
                CPLError(CE_Failure, CPLE_OpenFailed,
                         "Dataset %s not found in project %s", papszTables[i],
                         pszProjectId);
                CSLDestroy(papszTables);
                return FALSE;
            }
        }
        CSLDestroy(papszTables);
        bOpenedSingleDataset = nLayers == 1;

        // If OVERWRITE: YES, truncate the layer.
        if (nLayers == 1 &&
            CPLFetchBool(papszOpenOptionsIn, "OVERWRITE", false))
        {
            if (!bReadWrite)
            {
                CPLError(CE_Failure, CPLE_AppDefined,
                         "The OVERWRITE open option requires update mode");
                return FALSE;
            }
            if (!TruncateDataset(papoLayers[0]->GetTableName()))
                return FALSE;
        }
        return TRUE;
    }

    // Print the list if the 'datasets' word is in the filename, but no dataset
    // is specified
    const bool bPrint = strstr(pszFilename, "datasets") != nullptr;
    if (bPrint || !bReadWrite)
        OpenAllDatasets(bPrint);

    return TRUE;
}

/************************************************************************/
/*                             GetAPIURL()                              */
/************************************************************************/

const char *OGRAmigoCloudDataSource::GetAPIURL() const
{
    return osAPIURL.c_str();
}

/************************************************************************/
/*                             FetchSRSId()                             */
/************************************************************************/

int OGRAmigoCloudDataSource::FetchSRSId(OGRSpatialReference *poSRS)

{
    if (poSRS == nullptr)
        return 0;

    OGRSpatialReference oSRS(*poSRS);
    // cppcheck-suppress uselessAssignmentPtrArg
    poSRS = nullptr;

    const char *pszAuthorityName = oSRS.GetAuthorityName();

    if (pszAuthorityName == nullptr || strlen(pszAuthorityName) == 0)
    {
        /* --------------------------------------------------------------------
         */
        /*      Try to identify an EPSG code */
        /* --------------------------------------------------------------------
         */
        oSRS.AutoIdentifyEPSG();

        pszAuthorityName = oSRS.GetAuthorityName();
        if (pszAuthorityName != nullptr && EQUAL(pszAuthorityName, "EPSG"))
        {
            const char *pszAuthorityCode = oSRS.GetAuthorityCode();
            if (pszAuthorityCode != nullptr && strlen(pszAuthorityCode) > 0)
            {
                /* Import 'clean' SRS */
                oSRS.importFromEPSG(atoi(pszAuthorityCode));

                pszAuthorityName = oSRS.GetAuthorityName();
            }
        }
    }
    /* -------------------------------------------------------------------- */
    /*      Check whether the EPSG authority code is already mapped to a    */
    /*      SRS ID.                                                         */
    /* -------------------------------------------------------------------- */
    if (pszAuthorityName != nullptr && EQUAL(pszAuthorityName, "EPSG"))
    {
        /* For the root authority name 'EPSG', the authority code
         * should always be integral
         */
        const int nAuthorityCode = atoi(oSRS.GetAuthorityCode());

        return nAuthorityCode;
    }

    return 0;
}

/************************************************************************/
/*                            ICreateLayer()                            */
/************************************************************************/

OGRLayer *
OGRAmigoCloudDataSource::ICreateLayer(const char *pszNameIn,
                                      const OGRGeomFieldDefn *poGeomFieldDefn,
                                      CSLConstList papszOptions)
{
    if (!bReadWrite)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return nullptr;
    }

    const auto eGType = poGeomFieldDefn ? poGeomFieldDefn->GetType() : wkbNone;
    const auto poSpatialRef =
        poGeomFieldDefn ? poGeomFieldDefn->GetSpatialRef() : nullptr;

    if (eGType != wkbNone && poSpatialRef == nullptr)
    {
        CPLError(CE_Warning, CPLE_AppDefined,
                 "Layer %s has no coordinate system. Its coordinates are "
                 "assumed to be WGS 84 longitudes and latitudes.",
                 pszNameIn);
    }
    else if (eGType != wkbNone)
    {
        OGRSpatialReference oWGS84;
        oWGS84.importFromEPSG(4326);
        const char *const apszOptions[] = {
            "IGNORE_DATA_AXIS_TO_SRS_AXIS_MAPPING=YES",
            "CRITERION=EQUIVALENT_EXCEPT_AXIS_ORDER_GEOGCRS", nullptr};
        if (!oWGS84.IsSame(poSpatialRef, apszOptions))
        {
            CPLError(CE_Failure, CPLE_NotSupported,
                     "Datasets can only be created in EPSG:4326. Reproject "
                     "layer %s first, for example with the -t_srs EPSG:4326 "
                     "option of ogr2ogr.",
                     pszNameIn);
            return nullptr;
        }
    }

    CPLString osName(pszNameIn);
    OGRAmigoCloudTableLayer *poLayer =
        new OGRAmigoCloudTableLayer(this, osName);
    const bool bGeomNullable =
        CPLFetchBool(papszOptions, "GEOMETRY_NULLABLE", true);
    OGRSpatialReference *poSRSClone = nullptr;
    if (poSpatialRef)
    {
        poSRSClone = poSpatialRef->Clone();
        poSRSClone->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    }
    poLayer->SetDeferredCreation(eGType, poSRSClone, bGeomNullable);
    if (poSRSClone)
        poSRSClone->Release();
    papoLayers = (OGRAmigoCloudTableLayer **)CPLRealloc(
        papoLayers, (nLayers + 1) * sizeof(OGRAmigoCloudTableLayer *));
    papoLayers[nLayers++] = poLayer;

    return poLayer;
}

/************************************************************************/
/*                            DeleteLayer()                             */
/************************************************************************/

OGRErr OGRAmigoCloudDataSource::DeleteLayer(int iLayer)
{
    if (!bReadWrite)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Operation not available in read-only mode");
        return OGRERR_FAILURE;
    }

    if (iLayer < 0 || iLayer >= nLayers)
    {
        CPLError(CE_Failure, CPLE_AppDefined,
                 "Layer %d not in legal range of 0 to %d.", iLayer,
                 nLayers - 1);
        return OGRERR_FAILURE;
    }

    /* -------------------------------------------------------------------- */
    /*      Blow away our OGR structures related to the layer.  This is     */
    /*      pretty dangerous if anything has a reference to this layer!     */
    /* -------------------------------------------------------------------- */
    CPLString osDatasetId = papoLayers[iLayer]->GetDatasetId();

    CPLDebug("AMIGOCLOUD", "DeleteLayer(%s)", osDatasetId.c_str());

    int bDeferredCreation = papoLayers[iLayer]->GetDeferredCreation();
    papoLayers[iLayer]->CancelDeferredCreation();
    delete papoLayers[iLayer];
    memmove(papoLayers + iLayer, papoLayers + iLayer + 1,
            sizeof(void *) * (nLayers - iLayer - 1));
    nLayers--;
    bOpenedSingleDataset = false;

    if (osDatasetId.empty())
        return OGRERR_NONE;

    if (!bDeferredCreation)
    {
        std::stringstream url;
        url << std::string(GetAPIURL())
            << "/users/0/projects/" + std::string(GetProjectId()) +
                   "/datasets/" + osDatasetId.c_str();
        if (!RunDELETE(url.str().c_str()))
        {
            return OGRERR_FAILURE;
        }
    }

    return OGRERR_NONE;
}

/************************************************************************/
/*                             MaskToken()                              */
/************************************************************************/

static std::string MaskToken(const char *pszText, const CPLString &osToken)
{
    return CPLString(pszText).replaceAll(osToken, "***");
}

/************************************************************************/
/*                          MaskTokenHandler()                          */
/*                                                                      */
/*      Error handler that keeps the token out of debug messages, and   */
/*      stores errors so that they can be emitted without the token.    */
/************************************************************************/

namespace
{
struct MaskTokenHandlerData
{
    CPLString osToken{};
    std::vector<CPLErrorHandlerAccumulatorStruct> aoErrors{};
};
}  // namespace

static void CPL_STDCALL MaskTokenHandler(CPLErr eErrClass, CPLErrorNum nError,
                                         const char *pszMessage)
{
    auto psData =
        static_cast<MaskTokenHandlerData *>(CPLGetErrorHandlerUserData());
    const std::string osMessage = MaskToken(pszMessage, psData->osToken);
    if (eErrClass == CE_Debug)
        CPLCallPreviousHandler(eErrClass, nError, osMessage.c_str());
    else
        psData->aoErrors.emplace_back(eErrClass, nError, osMessage.c_str());
}

/************************************************************************/
/*                               Fetch()                                */
/*                                                                      */
/*      Send a request with the API token.                              */
/************************************************************************/

CPLHTTPResult *OGRAmigoCloudDataSource::Fetch(const char *pszURL,
                                              CSLConstList papszOptions)
{
    std::string osURL(pszURL);
    osURL += osURL.find('?') == std::string::npos ? "?token=" : "&token=";
    osURL += osAPIKey;

    CPLStringList aosOptions(papszOptions);
    aosOptions.AddString(GetUserAgentOption().c_str());

    // Options take precedence over configuration options, so only set those
    // that the user has not configured.
    if (CPLGetConfigOption("GDAL_HTTP_CONNECTTIMEOUT", nullptr) == nullptr)
        aosOptions.SetNameValue("CONNECTTIMEOUT", "30");
    // The method set by CUSTOMREQUEST would apply to the next requests too
    if (aosOptions.FetchNameValue("CUSTOMREQUEST") == nullptr)
    {
        aosOptions.SetNameValue("PERSISTENT",
                                CPLSPrintf("AMIGOCLOUD:%p", this));
        bMustCleanPersistent = true;
    }

    const bool bIsGET = aosOptions.FetchNameValue("POSTFIELDS") == nullptr &&
                        aosOptions.FetchNameValue("CUSTOMREQUEST") == nullptr;
    if (bIsGET && CPLGetConfigOption("GDAL_HTTP_MAX_RETRY", nullptr) == nullptr)
        aosOptions.SetNameValue("MAX_RETRY", "3");
    // Seconds before the first retry. It grows for the next ones. The default
    // of GDAL is 30.
    if (CPLGetConfigOption("GDAL_HTTP_RETRY_DELAY", nullptr) == nullptr)
        aosOptions.SetNameValue("RETRY_DELAY", "1");

    MaskTokenHandlerData sData;
    sData.osToken = osAPIKey;
    CPLHTTPResult *psResult = nullptr;
    {
        CPLErrorHandlerPusher oPusher(MaskTokenHandler, &sData);
        psResult = CPLHTTPFetch(osURL.c_str(), aosOptions.List());
    }
    for (const auto &oError : sData.aoErrors)
        CPLError(oError.type, oError.no, "%s", oError.msg.c_str());
    return psResult;
}

/************************************************************************/
/*                             GetReason()                              */
/*                                                                      */
/*      Find the error message in a JSON reply. It is in "error",       */
/*      "detail", or a member with the name of an invalid parameter,    */
/*      and can be a string or an array of strings.                     */
/************************************************************************/

static std::string GetReason(json_object *poObj)
{
    if (poObj == nullptr || json_object_get_type(poObj) != json_type_object)
        return std::string();

    std::string osReason;
    json_object_iter it;
    it.key = nullptr;
    it.val = nullptr;
    it.entry = nullptr;
    json_object_object_foreachC(poObj, it)
    {
        json_object *poValue = it.val;
        if (json_object_get_type(poValue) == json_type_array)
            poValue = json_object_array_get_idx(poValue, 0);
        // "query" is the SQL sent by the driver
        if (json_object_get_type(poValue) != json_type_string ||
            EQUAL(it.key, "query"))
            continue;
        if (EQUAL(it.key, "error") || EQUAL(it.key, "detail"))
            return CPLString(json_object_get_string(poValue)).Trim();
        if (osReason.empty())
            osReason =
                std::string(it.key) + ": " + json_object_get_string(poValue);
    }
    return osReason;
}

/************************************************************************/
/*                             CheckReply()                             */
/*                                                                      */
/*      Emit an error if the request failed.                            */
/************************************************************************/

bool OGRAmigoCloudDataSource::CheckReply(const CPLHTTPResult *psResult) const
{
    if (psResult == nullptr)
        return false;

    const char *pszText =
        psResult->pabyData ? reinterpret_cast<const char *>(psResult->pabyData)
                           : "";
    const std::string osText = MaskToken(pszText, osAPIKey);
    const bool bIsHTML = psResult->pszContentType &&
                         STARTS_WITH(psResult->pszContentType, "text/html");
    if (psResult->pszErrBuf == nullptr && psResult->nStatus == 0 && !bIsHTML)
        return true;

    CPLDebug("AMIGOCLOUD", "Error reply: %s", osText.c_str());
    std::string osReason;
    if (bIsHTML)
    {
        osReason = "HTML page instead of data";
    }
    else
    {
        json_object *poObj = nullptr;
        {
            CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
            if (!osText.empty() && OGRJSonParse(osText.c_str(), &poObj, true))
                osReason = GetReason(poObj);
        }
        json_object_put(poObj);
        if (osReason.empty())
            osReason = osText.substr(0, 200);
    }
    if (!osReason.empty())
    {
        CPLError(CE_Failure, CPLE_AppDefined, "Error returned by server: %s",
                 osReason.c_str());
    }
    return false;
}

/************************************************************************/
/*                             ParseReply()                             */
/*                                                                      */
/*      Return the JSON object of a successful reply, or nullptr.       */
/*      Destroys psResult.                                              */
/************************************************************************/

json_object *OGRAmigoCloudDataSource::ParseReply(CPLHTTPResult *psResult) const
{
    json_object *poObj = nullptr;
    if (CheckReply(psResult) && psResult->pabyData != nullptr)
    {
        const char *pszText =
            reinterpret_cast<const char *>(psResult->pabyData);
        CPLDebug("AMIGOCLOUD", "Reply: %s",
                 MaskToken(pszText, osAPIKey).c_str());
        if (!OGRJSonParse(pszText, &poObj, true))
            poObj = nullptr;
    }
    CPLHTTPDestroyResult(psResult);

    if (poObj != nullptr && json_object_get_type(poObj) != json_type_object)
    {
        json_object_put(poObj);
        poObj = nullptr;
    }
    json_object *poError =
        poObj ? CPL_json_object_object_get(poObj, "error") : nullptr;
    if (poError != nullptr &&
        (json_object_get_type(poError) == json_type_string ||
         (json_object_get_type(poError) == json_type_array &&
          json_object_array_length(poError) > 0)))
    {
        CPLError(CE_Failure, CPLE_AppDefined, "Error returned by server: %s",
                 GetReason(poObj).c_str());
        json_object_put(poObj);
        poObj = nullptr;
    }
    return poObj;
}

/************************************************************************/
/*                              RunPOST()                               */
/************************************************************************/

json_object *OGRAmigoCloudDataSource::RunPOST(const char *pszURL,
                                              const char *pszPostData,
                                              const char *pszHeaders)
{
    char **papszOptions = nullptr;
    CPLString osPOSTFIELDS("POSTFIELDS=");
    if (pszPostData)
        osPOSTFIELDS += pszPostData;
    papszOptions = CSLAddString(papszOptions, osPOSTFIELDS);
    papszOptions = CSLAddString(papszOptions, pszHeaders);

    CPLHTTPResult *psResult = Fetch(pszURL, papszOptions);
    CSLDestroy(papszOptions);
    return ParseReply(psResult);
}

/************************************************************************/
/*                        GetFailedChangesets()                         */
/*                                                                      */
/*      Return the last changes that failed in the project, or nullptr. */
/************************************************************************/

json_object *OGRAmigoCloudDataSource::GetFailedChangesets()
{
    return RunGET(CPLSPrintf("%s/projects/%s/failed_changesets?limit=10",
                             GetAPIURL(), pszProjectId));
}

/************************************************************************/
/*                      GetLastFailedChangesetId()                      */
/************************************************************************/

GIntBig OGRAmigoCloudDataSource::GetLastFailedChangesetId()
{
    CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
    GIntBig nLastId = -1;
    json_object *poObj = GetFailedChangesets();
    json_object *poResults =
        poObj ? CPL_json_object_object_get(poObj, "results") : nullptr;
    if (poResults != nullptr &&
        json_object_get_type(poResults) == json_type_array)
    {
        const auto nResults = json_object_array_length(poResults);
        for (auto i = decltype(nResults){0}; i < nResults; ++i)
        {
            nLastId = std::max(
                nLastId,
                static_cast<GIntBig>(
                    json_object_get_int64(CPL_json_object_object_get(
                        json_object_array_get_idx(poResults, i), "id"))));
        }
    }
    json_object_put(poObj);
    return nLastId;
}

/************************************************************************/
/*                            GetJobStatus()                            */
/************************************************************************/

OGRAmigoCloudDataSource::JobStatus OGRAmigoCloudDataSource::GetJobStatus(
    const char *pszJobId, const Change &sChange, std::string &osError)
{
    CPLErrorStateBackuper oErrorStateBackuper(CPLQuietErrorHandler);
    JobStatus eStatus = JobStatus::PENDING;

    json_object *poObj =
        RunGET((std::string(GetAPIURL()) + "/me/jobs/" + pszJobId).c_str());
    if (poObj != nullptr)
    {
        const char *pszStatus =
            json_object_get_string(CPL_json_object_object_get(poObj, "status"));
        if (pszStatus != nullptr && EQUAL(pszStatus, "SUCCESS"))
            eStatus = JobStatus::SUCCESS;
        else if (pszStatus != nullptr && EQUAL(pszStatus, "FAILURE"))
        {
            eStatus = JobStatus::FAILURE;
            osError = json_object_to_json_string(poObj);
        }
        json_object_put(poObj);
        return eStatus;
    }

    // Project tokens are not allowed to read jobs, but they can read the last
    // changes that failed.
    poObj = GetFailedChangesets();
    json_object *poResults =
        poObj ? CPL_json_object_object_get(poObj, "results") : nullptr;
    if (poResults != nullptr &&
        json_object_get_type(poResults) == json_type_array)
    {
        const auto nResults = json_object_array_length(poResults);
        for (auto i = decltype(nResults){0}; i < nResults; ++i)
        {
            json_object *poResult = json_object_array_get_idx(poResults, i);
            if (json_object_get_int64(CPL_json_object_object_get(
                    poResult, "id")) <= sChange.nLastFailedId)
                continue;
            if (strstr(json_object_to_json_string(poResult),
                       sChange.osMarker.c_str()))
            {
                eStatus = JobStatus::FAILURE;
                const char *pszError = json_object_get_string(
                    CPL_json_object_object_get(poResult, "error"));
                osError = pszError ? CPLString(pszError).Trim() : "";
                break;
            }
        }
    }
    json_object_put(poObj);
    if (eStatus == JobStatus::FAILURE)
        return eStatus;

    return sChange.oIsDone() ? JobStatus::SUCCESS : JobStatus::PENDING;
}

/************************************************************************/
/*                           GetJobTimeout()                            */
/************************************************************************/

double OGRAmigoCloudDataSource::GetJobTimeout()
{
    return CPLAtof(CPLGetConfigOption("AMIGOCLOUD_JOB_TIMEOUT", "300"));
}

/************************************************************************/
/*                             WaitForJob()                             */
/************************************************************************/

bool OGRAmigoCloudDataSource::WaitForJob(const char *pszJobId,
                                         const Change &sChange)
{
    const double dfTimeout = GetJobTimeout();
    double dfWaited = 0;
    double dfDelay = 0.25;
    while (true)
    {
        std::string osError;
        const JobStatus eStatus = GetJobStatus(pszJobId, sChange, osError);
        if (eStatus == JobStatus::SUCCESS)
            return true;
        if (eStatus == JobStatus::FAILURE)
        {
            CPLError(CE_Failure, CPLE_AppDefined, "Job failed : %s",
                     osError.c_str());
            return false;
        }
        if (dfWaited >= dfTimeout)
        {
            CPLError(CE_Failure, CPLE_AppDefined,
                     "Job %s did not finish in %.0f seconds. The server may "
                     "still run it. The AMIGOCLOUD_JOB_TIMEOUT configuration "
                     "option can be increased.",
                     pszJobId, dfTimeout);
            return false;
        }
        CPLSleep(dfDelay);
        dfWaited += dfDelay;
        dfDelay = std::min(2 * dfDelay, 5.0);
    }
}

bool OGRAmigoCloudDataSource::TruncateDataset(const CPLString &tableName)
{
    // The reply is sent when the rows are deleted, unlike with a TRUNCATE
    // change, which runs in a job.
    json_object *poObj = RunSQL(
        ("DELETE FROM " + OGRAMIGOCLOUDEscapeIdentifier(tableName)).c_str());
    if (poObj == nullptr)
        return false;
    json_object_put(poObj);
    return true;
}

/************************************************************************/
/*                             RunDELETE()                              */
/************************************************************************/

bool OGRAmigoCloudDataSource::RunDELETE(const char *pszURL)
{
    char **papszOptions = nullptr;
    CPLString osPOSTFIELDS("CUSTOMREQUEST=DELETE");
    papszOptions = CSLAddString(papszOptions, osPOSTFIELDS);

    CPLHTTPResult *psResult = Fetch(pszURL, papszOptions);
    CSLDestroy(papszOptions);
    const bool bOK = CheckReply(psResult);
    CPLHTTPDestroyResult(psResult);
    return bOK;
}

/************************************************************************/
/*                               RunGET()                               */
/************************************************************************/

json_object *OGRAmigoCloudDataSource::RunGET(const char *pszURL)
{
    return ParseReply(Fetch(pszURL, nullptr));
}

/************************************************************************/
/*                         SkipToFirstKeyword()                         */
/*                                                                      */
/*      Skip white space, comments and parentheses.                     */
/************************************************************************/

static const char *SkipToFirstKeyword(const char *pszSQL)
{
    while (true)
    {
        if (isspace(static_cast<unsigned char>(*pszSQL)) || *pszSQL == '(')
        {
            pszSQL++;
            continue;
        }

        const char *pszEnd = nullptr;
        if (STARTS_WITH(pszSQL, "--"))
            pszEnd = strchr(pszSQL, '\n');
        else if (STARTS_WITH(pszSQL, "/*"))
            pszEnd = strstr(pszSQL + 2, "*/");
        if (pszEnd == nullptr)
            return pszSQL;
        pszSQL = pszEnd + (*pszEnd == '\n' ? 1 : 2);
    }
}

/************************************************************************/
/*                               RunSQL()                               */
/************************************************************************/

json_object *OGRAmigoCloudDataSource::RunSQL(const char *pszUnescapedSQL,
                                             int nLimit, GIntBig nOffset)
{
    CPLString osSQL;
    std::string pszAPIURL = GetAPIURL();
    osSQL = pszAPIURL + "/users/0/projects/" + CPLString(pszProjectId) + "/sql";
    const char *pszKeyword = SkipToFirstKeyword(pszUnescapedSQL);
    if (STARTS_WITH_CI(pszKeyword, "DELETE") ||
        STARTS_WITH_CI(pszKeyword, "INSERT") ||
        STARTS_WITH_CI(pszKeyword, "UPDATE"))
    {
        std::stringstream query;
        query << "{\"query\": \"" << OGRAMIGOCLOUDJsonEncode(pszUnescapedSQL)
              << "\"}";
        return RunPOST(osSQL.c_str(), query.str().c_str());
    }
    else
    {
        osSQL += "?query=";
        char *pszEscaped = CPLEscapeString(pszUnescapedSQL, -1, CPLES_URL);
        // CPLES_URL keeps '+', which the server decodes as a space
        osSQL += CPLString(pszEscaped).replaceAll("+", "%2B");
        CPLFree(pszEscaped);
        // Without a limit, the server returns the first 100 rows
        if (nLimit > 0)
            osSQL +=
                CPLSPrintf("&limit=%d&offset=" CPL_FRMT_GIB, nLimit, nOffset);
        return RunGET(osSQL.c_str());
    }
}

/************************************************************************/
/*                     OGRAMIGOCLOUDGetSingleRow()                      */
/************************************************************************/

json_object *OGRAMIGOCLOUDGetSingleRow(json_object *poObj)
{
    if (poObj == nullptr)
    {
        return nullptr;
    }

    json_object *poRows = CPL_json_object_object_get(poObj, "data");
    if (poRows == nullptr || json_object_get_type(poRows) != json_type_array ||
        json_object_array_length(poRows) != 1)
    {
        return nullptr;
    }

    json_object *poRowObj = json_object_array_get_idx(poRows, 0);
    if (poRowObj == nullptr ||
        json_object_get_type(poRowObj) != json_type_object)
    {
        return nullptr;
    }

    return poRowObj;
}

/************************************************************************/
/*                             ExecuteSQL()                             */
/************************************************************************/

OGRLayer *OGRAmigoCloudDataSource::ExecuteSQL(const char *pszSQLCommand,
                                              OGRGeometry *poSpatialFilter,
                                              const char *pszDialect)

{
    /* -------------------------------------------------------------------- */
    /*      Use generic implementation for recognized dialects              */
    /* -------------------------------------------------------------------- */
    if (IsGenericSQLDialect(pszDialect))
        return GDALDataset::ExecuteSQL(pszSQLCommand, poSpatialFilter,
                                       pszDialect);

    return ExecuteSQLInternal(pszSQLCommand, poSpatialFilter, pszDialect, true);
}

OGRLayer *OGRAmigoCloudDataSource::ExecuteSQLInternal(
    const char *pszSQLCommand, OGRGeometry *poSpatialFilter, const char *,
    bool bRunDeferredActions)

{
    if (bRunDeferredActions)
    {
        for (int iLayer = 0; iLayer < nLayers; iLayer++)
        {
            if (papoLayers[iLayer]->SyncToDisk() != OGRERR_NONE)
                return nullptr;
        }
    }

    /* Remove trailing semicolons, since the query is used as a subquery */
    std::string osSQL(pszSQLCommand);
    const size_t nLast = osSQL.find_last_not_of("; \t\r\n");
    osSQL.resize(nLast == std::string::npos ? 0 : nLast + 1);

    const char *pszKeyword = SkipToFirstKeyword(osSQL.c_str());
    if (!STARTS_WITH_CI(pszKeyword, "SELECT") &&
        !STARTS_WITH_CI(pszKeyword, "EXPLAIN") &&
        !STARTS_WITH_CI(pszKeyword, "WITH"))
    {
        if (!bReadWrite)
        {
            CPLError(CE_Failure, CPLE_NoWriteAccess,
                     "Only queries are allowed in read-only mode");
            return nullptr;
        }
        json_object_put(RunSQL(osSQL.c_str()));
        return nullptr;
    }

    OGRAmigoCloudResultLayer *poLayer =
        new OGRAmigoCloudResultLayer(this, osSQL.c_str());

    if (poSpatialFilter != nullptr)
        poLayer->SetSpatialFilter(poSpatialFilter);

    if (!poLayer->IsOK())
    {
        delete poLayer;
        return nullptr;
    }

    return poLayer;
}

/************************************************************************/
/*                          ReleaseResultSet()                          */
/************************************************************************/

void OGRAmigoCloudDataSource::ReleaseResultSet(OGRLayer *poLayer)

{
    delete poLayer;
}
