#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/workqueue.h>
#include <linux/gnss.h>

#define DEBUG_HEAD "express_gps"
#include <linux/teleport_express.h>
#include <linux/types.h>
typedef __u8  uint8_t;
typedef __s16 int16_t;
typedef __u16 uint16_t;
typedef __u32 uint32_t;

typedef struct {
  uint8_t    new_data:1;
  uint8_t    gps2dfix:1;
  uint8_t    gps3dfix:1;
  uint8_t    wp_reached:1;
  uint8_t    numsats:4;
} Status_Register;

typedef struct {
  int      lat;            //degree*10 000 000
  int      lon;            //degree*10 000 000
} GPS_Coordinates;

typedef struct {
    uint8_t prn;            // ID from 0~99
    uint8_t elevation;      // in degrees (maximun 90)
    uint8_t snr;            // SNR, 00-99 dB (null when not tracking)
    uint16_t azimuth;       // degrees from true north, 000 to 359
} GPS_Satellite;

// sometimes it's more efficient to read a block of registers, such as these ones which are all together consecutively
typedef struct {
    uint8_t active_sv_prn[12]; //current using PRN ID of satallies
    uint8_t num_sv_inview;
    uint8_t pdop;
    uint8_t hdop;
    uint8_t vdop;
    uint8_t month;
    uint8_t day;
    uint8_t hr;
    uint8_t min;
    uint8_t sec;
    uint16_t ground_speed;  // m/s*100
    uint16_t altitude;      // meters
    uint16_t speed_dir;     // speed directions in degree
    uint16_t year; 
    GPS_Satellite sv_inview[16];
} GPS_Detail;

typedef struct {
  uint16_t    date;         // days since Jan 1, 1980
  uint32_t    time;         // 1.100th seconds since midnight
} GPS_Detatime;

typedef struct _geodms {
    int16_t degrees;
    int16_t minutes;
    int fraction;
} geodms;

/* By default u-blox GPS fill its buffer every 1 second (1000 msecs) */
#define READ_TIME 500

typedef struct Express_GPS_Data {
    Status_Register status;
    GPS_Coordinates location;
    GPS_Detail detail;
}__attribute__((packed, aligned(4))) Express_GPS_Data;

typedef struct Express_Gps_Port {
	struct tty_port port;
	struct mutex port_write_mutex;
}Express_Gps_Port;

typedef struct Express_GPS_Dev_Info {
	Express_Status_Info status_info;
	Express_GPS_Data *dma_data;
	Express_GPS_Data *driver_data;
	struct mutex lock;

	struct tty_port *express_gps_tty_port;
	struct tty_driver *express_gps_tty_driver;
	Express_Gps_Port gps_port;
	int express_gps_is_open;
	struct file *express_gps_filp;

} Express_GPS_Dev_Info;

static Express_GPS_Dev_Info static_dev_info;

static const struct Express_Dev express_gnss_driver;

static void express_gps_read_worker(struct work_struct *private);

static DECLARE_DELAYED_WORK(express_gps_wq, express_gps_read_worker);

static void express_gps_irq_handle_worker(struct work_struct *private)
{
	mutex_lock(&static_dev_info.lock);
	static_dev_info.driver_data->detail = static_dev_info.dma_data->detail;
	static_dev_info.driver_data->location = static_dev_info.dma_data->location;
	static_dev_info.driver_data->status = static_dev_info.dma_data->status;
    printk("express_gps: %d %d",static_dev_info.driver_data->location.lat,static_dev_info.driver_data->location.lon);
	mutex_unlock(&static_dev_info.lock);
}

static DECLARE_WORK(express_gps_irq_wq, express_gps_irq_handle_worker);
/**
* @brief Calculates the checksum for a nmea sentence and appends the checksum to the sentence.
* The input nmea sentence can optionally start with $ character which will be ignored in the checksum. This function
* will add the checksum to the end of the input buffer (ex. "*47").
*
* @param nmea_sentence the buffer containing the nmea sentence. Must contain enough space to append the checksum value.
* @param output_length if not NULL, receives the total length of the string after the checksum string was added
* @param add_lf if non-zero, a line feed is added to the output after the checksum
* @returns The computed checksum value that was appended to the input nmea sentence.
*/
int nmea_checksum(char* nmea_sentence, int* output_length, int add_lf)
{
    // see this page for reference on computing nmea checksums
    // https://rietman.wordpress.com/2008/09/25/how-to-calculate-the-nmea-checksum/
    char* p = nmea_sentence;
    int checksum=0;
    if(*p=='$') p++;
    while(*p)
        checksum ^= *p++;
    *p++ = '*';
    p += sprintf(p, add_lf ? "%02x\n" : "%02x", checksum);
    if(output_length !=NULL)
        *output_length = p-nmea_sentence;
    return checksum;
}

/**
* @brief Converts decimal degrees in fixed-point (10e7) to degrees, minutes and fractional minutes.
* Display of latitude/longitude coordinates in NMEA sentences requires we specify in DDDMM.mmmm format. This converts
* our decimal degrees into these components using fixed-point math only. (Kernel drivers shouldnt use floating point processor)
*
* @param degrees The decimal degrees as a fixed-point value of degrees*10e7, Ex. 1234567890 is 123.456789 degrees.
* @param geo Holds the resulting components when degrees is converted to integer degrees, minutes and fractional minutes (DD MM.mmmmm)
*/
void degrees2dms(int micro_degrees, geodms* geo)
{
    /* Must use fixed point techniques to display lat/lon because kernel
     * drivers shouldnt use floating point.
     *
     * Portions taken from http://forum.arduino.cc/index.php?topic=111549.0
     *
     * Original code from link converted to degrees, minutes, seconds. We have to
     * convert to degrees, minutes then fractional minutes. We also use an extra
     * digit of precision than this example.
     *
     *   long micro_degrees = latitude;
     *   int  degrees = micro_degrees / 1000000L ;      // degrees = 123
     *   micro_degrees -= 1000000L * degrees ;          // micro_degrees = 456789
     *   long  milli_minutes = micro_degrees * 3 / 50 ; // miili_minutes = 27407
     *   int minutes = milli_minutes / 1000 ;           // minutes = 27
     *   milli_minutes -= 1000L * minutes ;             // milli_minutes = 407
     *   int centi_seconds = milli_minutes * 6 ;        // centi_seconds = 2442
     *   int seconds = deci_seconds / 10 ;              // seconds = 24
     *   centi_seconds -= 10 * seconds ;                // centi_seconds = 42
     */

    // ex. 1234567890
    int milli_minutes;
    int degrees, minutes;
    degrees = micro_degrees / 10000000 ;      // degrees = 123
    micro_degrees -= 10000000 * degrees ;          // micro_degrees = 4567890
    milli_minutes = micro_degrees * 3 / 5 ; // miili_minutes = 2740734    or *3/5 (and then by 10000 to get minutes)
    minutes = milli_minutes / 100000 ;           // minutes = 27
    milli_minutes -= 100000L * minutes ;             // milli_minutes = 407
    geo->degrees = (int16_t)degrees;
    geo->minutes = (int16_t)abs(minutes);
    geo->fraction = abs(milli_minutes);
}

/**
* @brief Formats a NMEA GPZDA sentence providing UTC date and time.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param detail The speed, altitude, and date/time registers from the GPS sensor data
*/
int nmea_zda(char* sout, int sout_length, GPS_Detail* detail)
{
    int len;

    /*
     * GPZDA  Date & Time
     *
     *   UTC, day, month, year, and local time zone.
     *
     *   $--ZDA,hhmmss.ss,xx,xx,xxxx,xx,xx
     *   hhmmss.ss = UTC
     *   xx = Day, 01 to 31
     *   xx = Month, 01 to 12
     *   xxxx = Year
     *   xx = Local zone description, 00 to +/- 13 hours
     *   xx = Local zone minutes description (keep same sign as hours)
     */
    len = sprintf(sout, "$GPZDA,"
            "%02d%02d%02d.%d,"        // time
            "%d,%d,%4d,"      // day, month, year
            "00,00",               // TZ hours,minutes
            detail->hr, detail->min, detail->sec/100,
            detail->sec %100,  // milliseconds
            detail->day, detail->month, detail->year
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);

    return len;

}

/**
* @brief Formats a NMEA GPGSA sentence providing GPS DOP and active satellites.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param status The status register from the GPS sensor data
* @param detail The speed, altitude, direction and date/time registers from the GPS sensor data
*/
int nmea_gsa(char* sout, int sout_length, Status_Register* status, GPS_Detail* detail)
{
    int len,i;
    char *pos = sout;

    /*
        GPS DOP and active satellites

        eg1. $GPGSA,A,3,,,,,,16,18,,22,24,,,3.6,2.1,2.2*3C
        eg2. $GPGSA,A,3,19,28,14,18,27,22,31,39,,,,,1.7,1.0,1.3*35

        1    = Mode:
            M=Manual, forced to operate in 2D or 3D
            A=Automatic, 3D/2D
        2    = Mode:
            1=Fix not available
            2=2D
            3=3D
        3-14 = IDs of SVs used in position fix (null for unused fields)
        15   = PDOP
        16   = HDOP
        17   = VDOP
     */
    pos += sprintf(sout, "$GPGSA,A,3,");
    for(i=0;i<12;++i)
    {
        if(i<status->numsats) 
        {
            pos += sprintf(pos,"%02d,",detail->active_sv_prn[i]);
        }
        else 
        {
            pos += sprintf(pos,",");
        }
    } 
    pos += sprintf(pos, "%d.%1d,%d.%1d,%d.%1d",
        detail->pdop/10,detail->pdop%10,
        detail->hdop/10,detail->hdop%10,
        detail->vdop/10,detail->vdop%10
    ); 

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);
    return len;   
}

/**
* @brief Formats a NMEA GPGSV sentence providing GPS DOP and active satellites.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param status The status register from the GPS sensor data
* @param detail The speed, altitude, direction and date/time registers from the GPS sensor data
*/
int nmea_gsv(char* sout, int sout_length, int sum_idx, int idx, Status_Register* status, GPS_Detail* detail)
{
    int len,i;
    char *pos = sout;

    /*
    eg. $GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00*74
        $GPGSV,3,2,11,14,25,170,00,16,57,208,39,18,67,296,40,19,40,246,00*74
        $GPGSV,3,3,11,22,42,067,42,24,14,311,43,27,05,244,00,,,,*4D

    1    = Total number of messages of this type in this cycle
    2    = Message number
    3    = Total number of SVs in view
    4    = SV PRN number
    5    = Elevation in degrees, 90 maximum
    6    = Azimuth, degrees from true north, 000 to 359
    7    = SNR, 00-99 dB (null when not tracking)
    8-11 = Information about second SV, same as field 4-7
    12-15= Information about third SV, same as field 4-7
    16-19= Information about fourth SV, same as field 4-7
     */
    pos += sprintf(sout, "$GPGSV,%d,%d,%d", sum_idx,idx,detail->num_sv_inview);
    for(i=0;i<4;++i)
    {
        if(idx==sum_idx && i>=detail->num_sv_inview%4) 
        {
            pos += sprintf(pos,",,,,");
        }
        else 
        {
            pos += sprintf(pos,",%02d,%02d,%03d,%02d",
                detail->sv_inview[(idx-1)*4+i].prn,
                detail->sv_inview[(idx-1)*4+i].elevation,
                detail->sv_inview[(idx-1)*4+i].azimuth,
                detail->sv_inview[(idx-1)*4+i].snr
                );
        }
    } 
    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);
    return len;   
}

/**
* @brief Formats a NMEA GPVTG sentence providing ground speed and it's direction.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param detail The speed, altitude, direction and date/time registers from the GPS sensor data
*/
int nmea_vtg(char* sout, int sout_length, GPS_Detail* detail)
{
    int len;

    /*
        $GPVTG,t,T,,,s.ss,N,s.ss,K*hh
        1    = Track made good
        2    = Fixed text 'T' indicates that track made good is relative to true north
        3    = not used
        4    = not used
        5    = Speed over ground in knots
        6    = Fixed text 'N' indicates that speed over ground in in knots
        7    = Speed over ground in kilometers/hour
        8    = Fixed text 'K' indicates that speed over ground is in kilometers/hour
        9    = Checksum
     */
    len = sprintf(sout, "$GPVTG,"
            "%d.%d,T," // Fixed text 'T' indicates that track made good is relative to true north
            "%d.%d,M,"  // Fixed text 'M' indicates that track made good is relative to magnetic north
            "%d.%02d,N,"      // Speed over ground in knots
            "%d.%02d,K",     // Speed over ground in kilometers/hours
            detail->speed_dir/10,detail->speed_dir%10,
            detail->speed_dir/10,detail->speed_dir%10,
            detail->ground_speed*54/1000,detail->ground_speed*54%1000,
            detail->ground_speed/10,detail->ground_speed%10  // milliseconds
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);
    return len;   
}

/**
* @brief Formats a NMEA GPHDT sentence providing ground speed and heading direction.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param detail The speed, altitude, direction and date/time registers from the GPS sensor data
*/
int nmea_hdt(char* sout, int sout_length, GPS_Detail* detail)
{
    int len;

    /*
        Actual vessel heading in degrees Ture produced by any device or system producing true heading.

        $--HDT,x.x,T
        x.x = Heading, degrees True
     */
    len = sprintf(sout, "$GPHDT,"
            "%d.%d,T", // Fixed text 'T' indicates that track made good is relative to true north
            detail->speed_dir/10,detail->speed_dir%10
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);
    return len;   
}

/**
* @brief Formats a NMEA GPGGA sentence from GPS sensor data.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param status The status register from the GPS sensor data
* @param location The lat/lon registers from the GPS sensor data
* @param detail The speed, altitude, course and date/time registers from the GPS sensor data
*/
int nmea_gga(char* sout, int sout_length, Status_Register* status, GPS_Coordinates* location, GPS_Detail* detail)
{
    int len;
    geodms dms_lat, dms_lon;

    degrees2dms(location->lat, &dms_lat);
    degrees2dms(location->lon, &dms_lon);

/* $GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47
    Where:
         GGA          Global Positioning System Fix Data
         123519       Fix taken at 12:35:19 UTC
         4807.038,N   Latitude 48 deg 07.038' N
         01131.000,E  Longitude 11 deg 31.000' E
         1            Fix quality: 0 = invalid
                           1 = GPS fix (SPS)
                           2 = DGPS fix
                           3 = PPS fix
                           4 = Real Time Kinematic
                           5 = Float RTK
                           6 = estimated (dead reckoning) (2.3 feature)
                           7 = Manual input mode
                           8 = Simulation mode
         08           Number of satellites being tracked
         0.9          Horizontal dilution of position
         545.4,M      Altitude, Meters, above mean sea level
         46.9,M       Height of geoid (mean sea level) above WGS84
                          ellipsoid
         (empty field) time in seconds since last DGPS update
         (empty field) DGPS station ID number
         *47          the checksum data, always begins with *
*/
    len = sprintf(sout, "$GPGGA,"
                          "%02d%02d%02d,"        // time
                          "%02d%02d.%06d,%c,"      // lat
                          "%03d%02d.%06d,%c,"      // lon
                          "%d,%d,"               // fix + sats
                          "%d.%d,"               // hdop
                          "%d.%d,M,"             // altitude + unit
                          "0.0,M,"             // height of geoid + unit
                          ",,",               // 2x empty fields plus checksum
                  detail->hr, detail->min, detail->sec/100,
                  (int)abs(dms_lat.degrees), dms_lat.minutes, dms_lat.fraction, (location->lat<0) ? 'S':'N',
                  (int)abs(dms_lon.degrees), dms_lon.minutes, dms_lon.fraction, (location->lon<0) ? 'W':'E',
                  status->gps3dfix
                  ? 2
                  : status->gps2dfix
                    ? 1
                    : 0,
                  status->numsats,
                  detail->hdop/10,detail->hdop%10,
                  detail->altitude/10,detail->altitude%10
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);

    return len;
}

/**
* @brief Recommended minimum specific GPS/Transit data.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param status The status register from the GPS sensor data
* @param location The lat/lon registers from the GPS sensor data
* @param detail The speed, altitude, course and date/time registers from the GPS sensor data
*/
int nmea_rmc(char* sout, int sout_length, Status_Register* status, GPS_Coordinates* location, GPS_Detail* detail)
{
    int len;
    geodms dms_lat, dms_lon;

    degrees2dms(location->lat, &dms_lat);
    degrees2dms(location->lon, &dms_lon);

    /* 
    eg4. $GPRMC,hhmmss.ss,A,llll.ll,a,yyyyy.yy,a,x.x,x.x,ddmmyy,x.x,a*hh
    1    = UTC of position fix
    2    = Data status (V=navigation receiver warning)
    3    = Latitude of fix
    4    = N or S
    5    = Longitude of fix
    6    = E or W
    7    = Speed over ground in knots
    8    = Track made good in degrees True
    9    = UT date
    10   = Magnetic variation degrees (Easterly var. subtracts from true course)
    11   = E or W
    12   = Checksum
    */
    len = sprintf(sout, "$GPRMC,"
                        "%02d%02d%02d.%02d,A,"        // time
                        "%02d%02d.%06d,%c,"      // lat
                        "%03d%02d.%06d,%c,"      // lon
                        "%d.%02d,"           // Speed over ground in knots
                        "%d.%01d,"            // indicates that track made good is relative to true north
                        "%2d%2d%2d,"         // data, month, and year
                        "0.0,E", //
                detail->hr, detail->min, detail->sec/100,detail->sec%100,
                (int)abs(dms_lat.degrees), dms_lat.minutes, dms_lat.fraction, (location->lat<0) ? 'S':'N',
                (int)abs(dms_lon.degrees), dms_lon.minutes, dms_lon.fraction, (location->lon<0) ? 'W':'E',
                detail->ground_speed*54/1000,detail->ground_speed*54%1000,
                detail->speed_dir/10,detail->speed_dir%10,
                detail->day, detail->month, detail->year%100
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);

    return len;
}

/**
* @brief Formats a NMEA GPGLL sentence from GPS sensor data.
* @param sout The output buffer that will receive the NMEA sentence
* @param sout_length The capacity of the output buffer for safety, typically use strlen(sout) when calling this function.
* @param status The status register from the GPS sensor data
* @param location The lat/lon registers from the GPS sensor data
* @param detail The speed, altitude, course and date/time registers from the GPS sensor data
*/
int nmea_ggl(char* sout, int sout_length, Status_Register* status, GPS_Coordinates* location, GPS_Detail* detail)
{
    int len;
    geodms dms_lat, dms_lon;

    degrees2dms(location->lat, &dms_lat);
    degrees2dms(location->lon, &dms_lon);

    /* $GPGLL,lll.ll,a,yyyyy.yy,a,hhmmss.ss,A
    llll.ll = Latitude of position
    a = N or S
    yyyyy.yy = Longitude of position
    a = E or W
    hhmmss.ss = UTC of position
    A = status: A = valid data
    */
    len = sprintf(sout, "$GPGLL,"
                          "%02d%02d.%06d,%c,"      // lat
                          "%03d%02d.%06d,%c,"      // lon
                          "%02d%02d%02d.00,"       // time
                          "A",                     // vaild data
                  (int)abs(dms_lat.degrees), dms_lat.minutes, dms_lat.fraction, (location->lat<0) ? 'S':'N',
                  (int)abs(dms_lon.degrees), dms_lon.minutes, dms_lon.fraction, (location->lon<0) ? 'W':'E',
                  detail->hr, detail->min, detail->sec
    );

    // add checksum
    len = sizeof(sout);
    nmea_checksum(sout, &len, 1);

    return len;
}

static void express_gps_read_worker(struct work_struct *private)
{
	Status_Register status;
	GPS_Coordinates location; 
	GPS_Detail detail;
    int i,num_gsv;

	char sout[256];
	int buf_size = 0;

	if (!static_dev_info.express_gps_is_open)
		return;
	mutex_lock(&(static_dev_info.lock));
	status = static_dev_info.driver_data->status;   // alias the return value as gps status

	if(status.gps2dfix || status.gps3dfix) {
		// read the current time from the device 
			detail = static_dev_info.driver_data->detail;

			location = static_dev_info.driver_data->location;
	} else {
		// no fix
		memset(&detail, 0, sizeof(detail));
		memset(&location, 0, sizeof(location));
	}


	buf_size = nmea_zda(sout, sizeof(sout), &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

	buf_size = nmea_vtg(sout, sizeof(sout), &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

	buf_size = nmea_hdt(sout, sizeof(sout), &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

    buf_size = nmea_rmc(sout, sizeof(sout), &status, &location, &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

	buf_size = nmea_ggl(sout, sizeof(sout), &status, &location, &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

    // Each GPGSV sentance can show at most 4 satellites info, (detail.num_sv_inview+3)/4 = how many GPGSV needed
    num_gsv = (detail.num_sv_inview+3)/4;
    for(i=0;i<num_gsv;++i)
    {
        buf_size = nmea_gsv(sout, sizeof(sout), num_gsv, i+1, &status, &detail);
        if(buf_size >0) {
            tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
        }
    }

    buf_size = nmea_gsa(sout, sizeof(sout), &status, &detail);
	if(buf_size >0) {
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
	}

	// format and output nmea GPGGA sentence
	buf_size = nmea_gga(sout, sizeof(sout), &status, &location, &detail);
	if(buf_size >0) { 
		tty_insert_flip_string(static_dev_info.express_gps_tty_port, sout, buf_size);
		tty_flip_buffer_push(static_dev_info.express_gps_tty_port);
	}
	mutex_unlock(&(static_dev_info.lock));
	/* resubmit the workqueue again */
	schedule_delayed_work(&express_gps_wq, msecs_to_jiffies(READ_TIME)); /* 0.5 sec delay */
}

static int express_gps_serial_open(struct tty_struct *tty, struct file *filp)
{
	if (static_dev_info.express_gps_is_open)
		return -EBUSY;

	static_dev_info.express_gps_filp = filp;
	static_dev_info.express_gps_tty_port = tty->port;
	static_dev_info.express_gps_tty_port->low_latency = true; /* make sure we push data immediately */
	static_dev_info.express_gps_is_open = true;

	schedule_delayed_work(&express_gps_wq, 0);

	return tty_port_open(&static_dev_info.gps_port.port, tty, filp);
}

static void express_gps_serial_close(struct tty_struct *tty, struct file *filp)
{
	if (!static_dev_info.express_gps_is_open)
		return;

	/* avoid stop when the denied (in open) file structure closes itself */
	if (static_dev_info.express_gps_filp != filp)
		return;

	static_dev_info.express_gps_is_open = false;
	static_dev_info.express_gps_filp = NULL;
	static_dev_info.express_gps_tty_port = NULL;

	tty_port_close(&static_dev_info.gps_port.port, tty, filp);
}

static int express_gps_serial_write(struct tty_struct *tty, const unsigned char *buf,
   int count)
{
   	if (!static_dev_info.express_gps_is_open)
		return 0;

	/* we don't write back to the GPS so just return same value here */
	return count;
}

static int express_gps_write_room(struct tty_struct *tty)
{
	if (!static_dev_info.express_gps_is_open)
		return 0;
		
	/* we don't write back to the GPS so just return some value here */
	return 1024;
}

static const struct tty_operations express_gps_serial_ops = {
   .open = express_gps_serial_open,
   .close = express_gps_serial_close,
   .write = express_gps_serial_write,
   .write_room = express_gps_write_room,
};

static struct tty_port_operations null_ops = { };

static void express_gps_probe(struct device *parent)
{
	int result = 0;

	express_status_info_init(&(static_dev_info.status_info),
				 &express_gnss_driver);

	static_dev_info.dma_data =
		kzalloc(sizeof(Express_GPS_Data), GFP_KERNEL);
		
	if (!static_dev_info.dma_data)
	{
		printk("express gps dma_data alloc failed!");
		return;
	}

	static_dev_info.driver_data =
		kzalloc(sizeof(Express_GPS_Data), GFP_KERNEL);
		
	if (!static_dev_info.driver_data)
	{
		printk("express gps driver_data alloc failed!");
		return;
	}

	mutex_init(&(static_dev_info.lock));

	mutex_init(&static_dev_info.gps_port.port_write_mutex);

	static_dev_info.express_gps_tty_driver = tty_alloc_driver(1,
				TTY_DRIVER_RESET_TERMIOS |
				TTY_DRIVER_REAL_RAW |
				TTY_DRIVER_UNNUMBERED_NODE);
	if (IS_ERR(static_dev_info.express_gps_tty_driver))
        return;
    // return PTR_ERR(static_dev_info.express_gps_tty_driver);

	if (!static_dev_info.express_gps_tty_driver)
		return;

	tty_port_init(&static_dev_info.gps_port.port);
	static_dev_info.gps_port.port.ops = &null_ops;

	static_dev_info.express_gps_tty_driver->owner = THIS_MODULE;
	static_dev_info.express_gps_tty_driver->driver_name = "express_gps";
	static_dev_info.express_gps_tty_driver->name = "ttyGPS";
	static_dev_info.express_gps_tty_driver->major = 0;
	static_dev_info.express_gps_tty_driver->minor_start = 96;
	static_dev_info.express_gps_tty_driver->type = TTY_DRIVER_TYPE_SERIAL;
	static_dev_info.express_gps_tty_driver->subtype = SERIAL_TYPE_NORMAL;
	static_dev_info.express_gps_tty_driver->flags = TTY_DRIVER_REAL_RAW;
	static_dev_info.express_gps_tty_driver->init_termios = tty_std_termios;
	static_dev_info.express_gps_tty_driver->init_termios.c_iflag = IGNCR | IXON;
	static_dev_info.express_gps_tty_driver->init_termios.c_oflag = OPOST;
	static_dev_info.express_gps_tty_driver->init_termios.c_cflag = B9600 | CS8 | CREAD |
		HUPCL | CLOCAL;
	static_dev_info.express_gps_tty_driver->init_termios.c_ispeed = 9600;
	static_dev_info.express_gps_tty_driver->init_termios.c_ospeed = 9600;
	tty_set_operations(static_dev_info.express_gps_tty_driver, &express_gps_serial_ops);
	tty_port_link_device(&static_dev_info.gps_port.port, static_dev_info.express_gps_tty_driver, 0);
	result = tty_register_driver(static_dev_info.express_gps_tty_driver);
	if (result) {
		printk("express gps register failed! %d",result);
		goto err;
	}

	static_dev_info.express_gps_filp = NULL;
	static_dev_info.express_gps_tty_port = NULL;
	static_dev_info.express_gps_is_open = false;

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.dma_data,
				     sizeof(Express_GPS_Data),
				     KERNEL_DATA_TYPE);

	static_dev_info.status_info.irq_enable = true;
	register_teleport_irq(&(static_dev_info.status_info), NULL);

	printk("express gps install ok");
	return;

err:
   put_tty_driver(static_dev_info.express_gps_tty_driver);
   tty_port_destroy(&static_dev_info.gps_port.port);
   return;
}

static void express_gps_remove(void)
{
	static_dev_info.status_info.irq_enable = false;
	release_all_teleport_irq(&(static_dev_info.status_info), NULL);

	tty_unregister_driver(static_dev_info.express_gps_tty_driver);
	put_tty_driver(static_dev_info.express_gps_tty_driver);
	tty_port_destroy(&static_dev_info.gps_port.port);

    kfree(static_dev_info.dma_data);
    kfree(static_dev_info.driver_data);

   return;
}

static void express_gps_irq_handle(Express_Status_Info *info, int buf_index,
				       int buf_len, void *private_data)
{
    if (!static_dev_info.status_info.irq_enable) {
		return;
	}
    schedule_work(&express_gps_irq_wq);
	return;
}

static const struct of_device_id express_gnss_of_match[] = {
	{ .compatible = "express_gps" },
	{}
};
MODULE_DEVICE_TABLE(of, express_gnss_of_match);

static const struct Express_Dev express_gnss_driver = {
	.device_id = EXPRESS_GPS_DEVICE_ID,
	.type = 1,
	.name = "express_gps",
	.probe = express_gps_probe,
	.remove = express_gps_remove,
	.irq_handle = express_gps_irq_handle,
};

module_express_driver(express_gnss_driver);

MODULE_AUTHOR("Cheng en Huang <diandian86@gmail.com>");
MODULE_DESCRIPTION("express GPS driver");
MODULE_LICENSE("GPL");