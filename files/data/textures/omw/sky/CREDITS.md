# Physical sky textures

`starmap.png`, `masser.jpg` and `secunda.jpg` come from VAIO in Rafael's Shader Pack
(Nexus Mods 53667, version 2.3), released under the GNU General Public License v3, the
same license as OpenMW. The Vulkan physical sky (`files/shaders/vulkan/physicalsky.glsl`
and the `sky*.comp` passes) is a port of VAIO's sky rendering.

## Clouds

`photo_sky_a.png`, `photo_sky_b.png` and `cloud_sprites.png` are made from photographs by
`enhanced/tools/cloudbake/bake_photo_sky.py`: each was separated into cloud opacity and
shade, single clouds were cut out, and everything was projected anew.

From Poly Haven (https://polyhaven.com), released under CC0 1.0: `kloofendal_48d_partly_cloudy_puresky`
(cumulus, drifting clouds), `sunflowers_puresky` (broken clouds, drifting clouds),
`mud_road_puresky` (overcast), `overcast_soil_puresky` and `quarry_cloudy` (storm),
`furry_clouds` (cirrus).

The storm clouds in the blue and alpha channels of `cloud_sprites.png` are adapted from
these photographs on Wikimedia Commons. `cloud_sprites.png` is therefore released under
CC BY-SA 4.0 (https://creativecommons.org/licenses/by-sa/4.0/), which is compatible with the
GNU General Public License v3. The number is the photograph's file name for the baker.

- 034: "2015-04-23 13 52 14 A developing cumulonimbus cloud over the Ruby Mountains of Elko County, Nevada viewed from Bullion Road (Elko County Route 720) about 3.6 miles north of Bullion, Nevada" by Famartin, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:2015-04-23_13_52_14_A_developing_cumulonimbus_cloud_over_the_Ruby_Mountains_of_Elko_County%2C_Nevada_viewed_from_Bullion_Road_%28Elko_County_Route_720%29_about_3.6_miles_north_of_Bullion%2C_Nevada.jpg
- 037: "2015-04-23 13 58 44 View north along Bullion Road (Elko County Route 720) about 4.5 miles north of Bullion, Nevada with a cumulonimbus clouds developing over the Ruby Mountains visible in the distance" by Famartin, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:2015-04-23_13_58_44_View_north_along_Bullion_Road_%28Elko_County_Route_720%29_about_4.5_miles_north_of_Bullion%2C_Nevada_with_a_cumulonimbus_clouds_developing_over_the_Ruby_Mountains_visible_in_the_distance.jpg
- 043: "2016-07-19 16 04 37 View north toward a developing thunderstorm cumulonimbus cloud from U.S. Route 340 near Shenandoah River Road just north of Shenandoah in Page County, Virginia" by Famartin, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:2016-07-19_16_04_37_View_north_toward_a_developing_thunderstorm_cumulonimbus_cloud_from_U.S._Route_340_near_Shenandoah_River_Road_just_north_of_Shenandoah_in_Page_County%2C_Virginia.jpg
- 087: "A cumulonimbus cloud over Denver in July" by Pelajanela, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:A_cumulonimbus_cloud_over_Denver_in_July.jpg
- 093: "Amazing clouds in the sky" by Himanshum14, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:Amazing_clouds_in_the_sky.jpg
- 015: "Shelf cloud - Flickr - otrow photography" by Šime Barešić from Drage, Croatia, CC0,
  https://commons.wikimedia.org/wiki/File:Shelf_cloud_-_Flickr_-_otrow_photography.jpg
- 000: "Eastern italy storm with shelf cloud, 9th July 2019" by Marek Wikipedista, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:Eastern_italy_storm_with_shelf_cloud%2C_9th_July_2019.jpg
- 017: "Storm Cloud" by ThaliaTraianou, CC BY-SA 4.0,
  https://commons.wikimedia.org/wiki/File:Storm_Cloud.JPG
