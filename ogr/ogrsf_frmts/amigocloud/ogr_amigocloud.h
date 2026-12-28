/******************************************************************************
 *
 * Project:  AMIGOCLOUD Translator
 * Purpose:  Definition of classes for OGR AmigoCloud driver.
 * Author:   Victor Chernetsky, <victor at amigocloud dot com>
 *
 ******************************************************************************
 * Copyright (c) 2015, Victor Chernetsky, <victor at amigocloud dot com>
 *
 * SPDX-License-Identifier: MIT
 ****************************************************************************/

#ifndef OGR_AMIGOCLOUD_H_INCLUDED
#define OGR_AMIGOCLOUD_H_INCLUDED

#include "ogrsf_frmts.h"

#include "cpl_json_header.h"
#include "cpl_hash_set.h"
#include "cpl_http.h"

#include <vector>
#include <string>

#include <cstdlib>
#include <functional>

json_object *OGRAMIGOCLOUDGetSingleRow(json_object *poObj);
CPLString OGRAMIGOCLOUDEscapeIdentifier(const char *pszStr);
std::string OGRAMIGOCLOUDJsonEncode(const std::string &value);
bool OGRAMIGOCLOUDIsValidAmigoId(const std::string &osAmigoId);

// The FID is made of the first hexadecimal digits of amigo_id. 15 of them are
// 60 bits, so that the FID is always positive.
constexpr int AMIGOCLOUD_FID_DIGITS = 15;
constexpr int AMIGOCLOUD_AMIGO_ID_DIGITS = 32;

/************************************************************************/
/*                      OGRAmigoCloudGeomFieldDefn                      */
/************************************************************************/

class OGRAmigoCloudGeomFieldDefn final : public OGRGeomFieldDefn
{
  public:
    int nSRID;

    OGRAmigoCloudGeomFieldDefn(const char *pszNameIn, OGRwkbGeometryType eType)
        : OGRGeomFieldDefn(pszNameIn, eType), nSRID(0)
    {
    }

    ~OGRAmigoCloudGeomFieldDefn() override;
};

/************************************************************************/
/*                          OGRAmigoCloudLayer                          */
/************************************************************************/
class OGRAmigoCloudDataSource;

class OGRAmigoCloudLayer CPL_NON_FINAL : public OGRLayer
{
  protected:
    OGRAmigoCloudDataSource *poDS;

    OGRFeatureDefn *poFeatureDefn;
    CPLString osBaseSQL;
    // Whether the server has tested the shape of the rows of the current page
    bool bSpatialFilterDone = false;
    CPLString osFIDColName;

    int bEOF;
    int nFetchedObjects;
    int iNextInFetchedObjects;
    GIntBig iNext;
    json_object *poCachedObj;
    int nPageSize;
    bool bLastPage = false;  // whether the server has no more rows

    // amigo_id of the rows seen so far. Empty if several rows have this FID.
    std::map<GIntBig, std::string> mFIDs;

    GIntBig RegisterAmigoId(const std::string &osAmigoId);

    virtual OGRFeature *GetNextRawFeature();
    OGRFeature *BuildFeature(json_object *poRowObj);

    void EstablishLayerDefn(const char *pszLayerName, json_object *poObjIn);
    OGRSpatialReference *GetSRS(const char *pszGeomCol, int *pnSRID);
    virtual CPLString GetSRS_SQL(const char *pszGeomCol) = 0;

  public:
    explicit OGRAmigoCloudLayer(OGRAmigoCloudDataSource *poDS);
    ~OGRAmigoCloudLayer() override;

    void ResetReading() override;
    OGRFeature *GetNextFeature() override;

    const OGRFeatureDefn *GetLayerDefn() const override;
    virtual OGRFeatureDefn *GetLayerDefnInternal(json_object *poObjIn) = 0;
    virtual json_object *FetchNewFeatures(GIntBig iNext);

    bool TestCapability(const char *) const override;

    GDALDataset *GetDataset() override;
};

/************************************************************************/
/*                       OGRAmigoCloudTableLayer                        */
/************************************************************************/

class OGRAmigoCloudTableLayer final : public OGRAmigoCloudLayer
{
    CPLString osTableName;
    CPLString osName;
    CPLString osDatasetId;
    CPLString osQuery;
    CPLString osWHERE;
    CPLString osSELECTWithoutWHERE;

    std::vector<std::string> vsDeferredInsertChangesets;
    std::string osFirstDeferredAmigoId;
    GIntBig nNextFID;

    int bDeferredCreation;
    bool bCreationFailed = false;
    size_t nMaxChunkSize;
    size_t nDeferredSize = 0;  // of vsDeferredInsertChangesets, in bytes

    std::string osLastAmigoId;  // of the last row read

    // Whether osWHERE tests the shape of the spatial filter, or only its
    // bounding box
    bool bWhereHasIntersects = false;
    bool bIntersectsRefused = false;  // by the server, for the current filter

    void BuildWhere();
    std::string GetIntersectsSQL() const;
    json_object *RunFilteredSQL(const char *pszSQL, int nLimit = 0);
    bool CanCountOnServer() const;
    std::string GetColumns() const;
    void ReadSchema();
    std::string GetAmigoId(GIntBig nFID);
    OGRErr RunUpdateOrDelete(const char *pszSQL);

    CPLString GetSRS_SQL(const char *pszGeomCol) override;

  public:
    OGRAmigoCloudTableLayer(OGRAmigoCloudDataSource *poDS, const char *pszId,
                            const char *pszName = nullptr);
    ~OGRAmigoCloudTableLayer() override;

    const char *GetName() const override
    {
        return osName.c_str();
    }

    const char *GetTableName()
    {
        return osTableName.c_str();
    }

    const char *GetDatasetId()
    {
        return osDatasetId.c_str();
    }

    OGRFeatureDefn *GetLayerDefnInternal(json_object *poObjIn) override;
    void ResetReading() override;
    json_object *FetchNewFeatures(GIntBig iNext) override;

    GIntBig GetFeatureCount(int bForce = TRUE) override;
    OGRFeature *GetFeature(GIntBig nFeatureId) override;

    bool TestCapability(const char *) const override;

    OGRErr CreateField(const OGRFieldDefn *poField,
                       int bApproxOK = TRUE) override;

    OGRFeature *GetNextRawFeature() override;

    OGRErr ICreateFeature(OGRFeature *poFeature) override;
    OGRErr ISetFeature(OGRFeature *poFeature) override;
    OGRErr IUpdateFeature(OGRFeature *poFeature, int nUpdatedFieldsCount,
                          const int *panUpdatedFieldsIdx,
                          int nUpdatedGeomFieldsCount,
                          const int *panUpdatedGeomFieldsIdx,
                          bool bUpdateStyleString) override;
    OGRErr DeleteFeature(GIntBig nFID) override;

    virtual OGRErr ISetSpatialFilter(int iGeomField,
                                     const OGRGeometry *poGeom) override;
    OGRErr SetAttributeFilter(const char *) override;
    OGRErr SetIgnoredFields(CSLConstList papszFields) override;

    OGRErr IGetExtent(int iGeomField, OGREnvelope *psExtent,
                      bool bForce) override;

    void SetDeferredCreation(OGRwkbGeometryType eGType,
                             OGRSpatialReference *poSRS, int bGeomNullable);

    static CPLString GetAmigoCloudType(const OGRFieldDefn &oField);

    OGRErr RunDeferredCreationIfNecessary();

    int GetDeferredCreation() const
    {
        return bDeferredCreation;
    }

    void CancelDeferredCreation()
    {
        bDeferredCreation = FALSE;
    }

    OGRErr FlushDeferredInsert();
    OGRErr AddColumn(const OGRFieldDefn &oField);
    OGRErr SyncToDisk() override;
    bool IsDatasetExists();
};

/************************************************************************/
/*                       OGRAmigoCloudResultLayer                       */
/************************************************************************/

class OGRAmigoCloudResultLayer final : public OGRAmigoCloudLayer
{
    OGRFeature *poFirstFeature;

    CPLString GetSRS_SQL(const char *pszGeomCol) override;

  public:
    OGRAmigoCloudResultLayer(OGRAmigoCloudDataSource *poDS,
                             const char *pszRawStatement);
    ~OGRAmigoCloudResultLayer() override;

    OGRFeatureDefn *GetLayerDefnInternal(json_object *poObjIn) override;
    void ResetReading() override;
    OGRFeature *GetNextRawFeature() override;

    int IsOK();
};

/************************************************************************/
/*                       OGRAmigoCloudDataSource                        */
/************************************************************************/

class OGRAmigoCloudDataSource final : public GDALDataset
{
    char *pszProjectId;

    OGRAmigoCloudTableLayer **papoLayers;
    int nLayers;
    bool bReadWrite;
    bool bOpenedSingleDataset = false;  // with datasets=ID

    std::string osAPIURL{};
    CPLString osAPIKey;

    bool bMustCleanPersistent;

    CPLString osCurrentSchema;
    // TODO(schwehr): Can bHasOGRMetadataFunction be a bool?
    int bHasOGRMetadataFunction;

    enum class JobStatus
    {
        PENDING,
        SUCCESS,
        FAILURE
    };

    CPLHTTPResult *Fetch(const char *pszURL, CSLConstList papszOptions);
    bool CheckReply(const CPLHTTPResult *psResult) const;
    json_object *ParseReply(CPLHTTPResult *psResult) const;

    json_object *GetFailedChangesets();

  public:
    /** A change that the server makes in a job. Project tokens cannot read
     * jobs, so this tells how to find out if it is done or has failed. */
    struct Change
    {
        // Whether the change is visible
        std::function<bool()> oIsDone{};
        // Text that identifies it in the list of failed changes...
        std::string osMarker{};
        // ... where only the entries after this one are considered
        GIntBig nLastFailedId = -1;
    };

  private:
    JobStatus GetJobStatus(const char *pszJobId, const Change &sChange,
                           std::string &osError);

  public:
    OGRAmigoCloudDataSource();
    ~OGRAmigoCloudDataSource() override;

    int Open(const char *pszFilename, char **papszOpenOptions, int bUpdate);
    CPLErr Close(GDALProgressFunc = nullptr, void * = nullptr) override;

    int GetLayerCount() const override
    {
        return nLayers;
    }

    const OGRLayer *GetLayer(int) const override;
    OGRLayer *GetLayerByName(const char *) override;

    bool TestCapability(const char *) const override;

    virtual OGRLayer *ICreateLayer(const char *pszName,
                                   const OGRGeomFieldDefn *poGeomFieldDefn,
                                   CSLConstList papszOptions) override;
    OGRErr DeleteLayer(int) override;

    OGRLayer *ExecuteSQL(const char *pszSQLCommand,
                         OGRGeometry *poSpatialFilter,
                         const char *pszDialect) override;
    void ReleaseResultSet(OGRLayer *poLayer) override;

    const char *GetAPIURL() const;

    bool IsReadWrite() const
    {
        return bReadWrite;
    }

    const char *GetProjectId()
    {
        return pszProjectId;
    }

    json_object *
    RunPOST(const char *pszURL, const char *pszPostData,
            const char *pszHeaders = "HEADERS=Content-Type: application/json");
    json_object *RunGET(const char *pszURL);
    bool RunDELETE(const char *pszURL);
    json_object *RunSQL(const char *pszUnescapedSQL, int nLimit = 0,
                        GIntBig nOffset = 0);

    const CPLString &GetCurrentSchema()
    {
        return osCurrentSchema;
    }

    static int FetchSRSId(OGRSpatialReference *poSRS);

    static std::string GetUserAgentOption();

    int IsAuthenticatedConnection()
    {
        return !osAPIKey.empty();
    }

    int HasOGRMetadataFunction()
    {
        return bHasOGRMetadataFunction;
    }

    void SetOGRMetadataFunction(int bFlag)
    {
        bHasOGRMetadataFunction = bFlag;
    }

    OGRLayer *ExecuteSQLInternal(const char *pszSQLCommand,
                                 OGRGeometry *poSpatialFilter = nullptr,
                                 const char *pszDialect = nullptr,
                                 bool bRunDeferredActions = false);

    // Vector of (id, name)
    bool ReadDatasetList(
        std::vector<std::pair<std::string, std::string>> &aoDatasets);
    void OpenAllDatasets(bool bPrint);
    static double GetJobTimeout();
    GIntBig GetLastFailedChangesetId();
    bool WaitForJob(const char *pszJobId, const Change &sChange);
    bool TruncateDataset(const CPLString &tableName);
};

#endif /* ndef OGR_AMIGOCLOUD_H_INCLUDED */
