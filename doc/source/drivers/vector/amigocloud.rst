.. _vector.amigocloud:

================================================================================
AmigoCloud
================================================================================

.. shortname:: AmigoCloud

.. build_dependencies:: libcurl

This driver can connect to the AmigoCloud API services. GDAL/OGR must be built
with Curl support in order for the AmigoCloud driver to be compiled.

The driver supports read and write operations.

Driver capabilities
-------------------

.. supports_create::

.. supports_georeferencing::

.. supports_virtualio::

Dataset name syntax
-------------------

The minimal syntax to open a AmigoCloud datasource is:

.. code-block::

   AmigoCloud:[project_id]

Additional optional parameters can be specified after the ':' sign.
Currently the following one is supported :

-  **datasets=dataset_id1[,dataset_id2, ..]**: A list of AmigoCloud
   dataset IDs. This is necessary when you need to access a particular
   AmigoCloud dataset.

If several parameters are specified, they must be separated by a space.

Without this parameter, all the datasets of the project are opened in read-only
mode, as layers with the name of the dataset. In update mode, no dataset is
opened, and new ones can be created.

If the ``datasets`` word is given without IDs, the driver prints the list of
available datasets for the given project.

For example: **"AmigoCloud:1234 datasets"**

.. code-block::

    List of available datasets for project id: 1234
    | id        | name
    |-----------|-------------------
    | 5551      | points
    | 5552      | lines

Authentication
--------------

All the access permissions are defined by AmigoCloud backend.

Authenticated access is obtained by specifying the API key given in the
AmigoCloud dashboard web interface. It is specified with, in order of
precedence, the :oo:`AMIGOCLOUD_API_KEY` open option,
``AMIGOCLOUD_API_KEY=value`` in the dataset name, or the
:config:`AMIGOCLOUD_API_KEY` configuration option.

Geometry
--------

The OGR driver will report as many geometry fields as available in the
layer, following RFC 41.

Filtering
---------

The driver will forward the bounding box of any spatial filter set with
:cpp:func:`OGRLayer::SetSpatialFilter` to the server, and its shape if it is a
valid geometry of moderate size (up to about 90 vertices). If the server cannot
test the shape, for example because the dataset contains geometry collections,
GDAL does it on the features received. Attribute filters set with
:cpp:func:`OGRLayer::SetAttributeFilter` are also forwarded to the server.

Write support
-------------

Dataset creation and deletion is possible.

Datasets are always stored in EPSG:4326, with coordinates in longitude, latitude
order. Layers in another coordinate system must be reprojected first, for
example with the ``-t_srs EPSG:4326`` option of :program:`ogr2ogr`.

Write support is only enabled when the datasource is opened in update
mode.

The mapping between the operations of the AmigoCloud service and the OGR
concepts is the following :

- :cpp:func:`OGRLayer::CreateFeature` <==> ``INSERT`` operation
- :cpp:func:`OGRLayer::SetFeature` <==> ``UPDATE`` operation
- :cpp:func:`OGRLayer::UpdateFeature` <==> ``UPDATE`` operation of the given
  fields only
- :cpp:func:`OGRLayer::DeleteFeature` <==> ``DELETE`` operation
- :cpp:func:`OGRLayer::CreateField` <==> ``ADD COLUMN`` operation
- :cpp:func:`GDALDataset::CreateLayer` <==> ``CREATE TABLE`` operation
- :cpp:func:`GDALDataset::DeleteLayer` <==> ``DROP TABLE`` operation

The OGR FID is made of the first 15 hexadecimal digits of ``amigo_id``, the
identifier of a row. For new features, the driver generates a random
``amigo_id``, unless this field is set.

Updates and deletions are sent to the server immediately. New features are kept
in memory, and sent together when they reach the size set by
:config:`AMIGOCLOUD_MAX_CHUNK_SIZE`, when the layer is read or updated, and when
:cpp:func:`OGRLayer::SyncToDisk`, :cpp:func:`GDALDataset::FlushCache` or
:cpp:func:`GDALDataset::Close` is called. Errors are reported at that time. If
the server refuses a feature, none of those sent in the same request are
inserted.

Field names are converted to lowercase, and characters other than letters and
digits are replaced by underscores. Geometries are converted to the type of the
column: single geometries to multi ones, and 2D or 3D. Date-times with a known
time zone are converted to UTC.

Open options
------------

|about-open-options|
The following open options are available:

-  .. oo:: AMIGOCLOUD_API_KEY

      API token.

-  .. oo:: AMIGOCLOUD_API_URL
      :default: https://app.amigocloud.com/api/v1
      :since: 3.14

      URL of the API, to use another server. It takes precedence over the
      :config:`AMIGOCLOUD_API_URL` configuration option.

-  .. oo:: OVERWRITE
      :choices: YES, NO
      :default: NO

      Whether to delete all the rows of the dataset when it is opened. Only
      possible in update mode, with a single dataset in ``datasets=``.

Layer creation options
----------------------

|about-layer-creation-options|
The following layer creation options are available:

-  .. lco:: GEOMETRY_NULLABLE
      :choices: YES, NO
      :default: YES

      Whether the values of the geometry column can be NULL.

Configuration options
---------------------

|about-config-options|
The following configuration options are available:

-  .. config:: AMIGOCLOUD_API_URL
      :default: https://app.amigocloud.com/api/v1

      Can be used to point to another server.

-  .. config:: AMIGOCLOUD_JOB_TIMEOUT
      :choices: <seconds>
      :default: 300
      :since: 3.14

      How long to wait for the server to create a dataset or insert features.

-  .. config:: AMIGOCLOUD_MAX_CHUNK_SIZE
      :choices: <megabytes>
      :default: 15

      New features are kept in memory, and sent to the server when they reach
      this size.

-  .. config:: AMIGOCLOUD_PAGE_SIZE
      :choices: <integer>
      :default: 1000
      :since: 3.14

      Number of rows to read per request, up to 1000.

-  .. config:: AMIGOCLOUD_API_KEY

      See usage examples.

Requests that read data are sent again up to 3 times if the server is busy, and
the connection timeout is 30 seconds. This can be changed with the
:config:`GDAL_HTTP_MAX_RETRY`, :config:`GDAL_HTTP_RETRY_DELAY` and
:config:`GDAL_HTTP_CONNECTTIMEOUT` configuration options.

Examples
--------

.. example::
   :title: Different ways to provide AmigoCloud API token

   .. code-block:: bash
   
       ogrinfo --config AMIGOCLOUD_API_KEY abcdefghijklmnopqrstuvw -al "AmigoCloud:1234 datasets=987"
       ogrinfo -oo AMIGOCLOUD_API_KEY=abcdefghijklmnopqrstuvw -al "AmigoCloud:1234 datasets=987"
       env AMIGOCLOUD_API_KEY=abcdefghijklmnopqrstuvw ogrinfo -al "AmigoCloud:1234 datasets=987"
   
   .. code-block::
   
       export AMIGOCLOUD_API_KEY=abcdefghijklmnopqrstuvw
       ogrinfo -al "AmigoCloud:1234 datasets=987"
   
.. example::
   :title: Show list of datasets

   .. code-block:: console
   
       $ ogrinfo -ro "AmigoCloud:1234 datasets"
       List of available datasets for project id: 1234
       | id        | name
       |-----------|-------------------
       | 5551      | points
       | 5552      | lines

.. example:: 
   :title: Accessing data from a list of datasets

   .. code-block:: bash
   
       ogrinfo -ro "AmigoCloud:1234 datasets=1234,1235"

.. example::
   :title: Creating and populating a table from a shapefile

   .. code-block::
   
       ogr2ogr -f AmigoCloud "AmigoCloud:1234" myshapefile.shp

.. example::
   :title: Append the data to an existing table (dataset id: 12345) from a shapefile

   .. code-block:: bash
   
       ogr2ogr -f AmigoCloud "AmigoCloud:1234 datasets=12345" myshapefile.shp
   
   or
   
   .. code-block:: bash
   
       ogr2ogr -append -f AmigoCloud "AmigoCloud:1234 datasets=12345" myshapefile.shp

.. example::
   :title: Overwriting the data of an existing table (dataset id: 12345) with data from a shapefile

   .. code-block:: bash
   
       ogr2ogr -append -doo OVERWRITE=YES -f AmigoCloud "AmigoCloud:1234 datasets=12345" myshapefile.shp

.. example::
   :title: Delete existing dataset (dataset id: 12345) and create a new one with data from a shapefile

   .. code-block:: bash
   
       ogr2ogr -overwrite -f AmigoCloud "AmigoCloud:1234 datasets=12345" myshapefile.shp

.. example::
   :title: Overwriting the data of an existing table (dataset id: 12345) with data from a shapefile. 
   
   Filter the only the records with values of the field "visited_on"
   after 2017-08-20
   
   .. code-block:: bash
   
       ogr2ogr -append -doo OVERWRITE=YES -f AmigoCloud "AmigoCloud:1234 datasets=12345" -where "visited_on > '2017-08-20'" myshapefile.shp

See Also
--------

-  `AmigoCloud API Token management <https://app.amigocloud.com/accounts/tokens>`__
-  `AmigoCloud API Browser <https://app.amigocloud.com/api/v1/>`__
