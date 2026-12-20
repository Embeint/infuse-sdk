.. _embedded_sample_net_halow_camera_trap:

HaLow Camera Trap
#################

This sample implements a camera trap on the Morse Micro MM8108-EKH05
evaluation kit, combining the OV5640 camera module on the camera header
with Wi-Fi HaLow connectivity.

The camera nodes defined by the board are disabled by default, as the
camera clock runs from boot once enabled. This sample enables them through
``app.overlay``, and configures the DCMI peripheral in snapshot mode.

Once Wi-Fi has an IPv4 address, the sample targets five 320x240 YUYV images
per second. The sensor streams between snapshots and has 250 ms to settle
after each start. DCMI captures a single frame for each snapshot. The sample
sends the image as uncompressed 8-bit YCbCr 4:2:2 over RTP (RFC 4175).

Set ``CONFIG_HALOW_CAMERA_TRAP_SENSOR_STANDBY=y`` to stop the sensor between
snapshots. This reduces power consumption and lowers the capture rate because
the sensor must settle before each snapshot.

Building
********

.. code-block:: console

   west build -b mm8108_ekh05/stm32u585xx --sysbuild infuse-sdk/samples/net/halow_camera_trap

Viewing the stream
******************

By default the camera sends directly to ``192.168.20.8`` on UDP port ``5004``.
Run GStreamer on the receiving host.

.. code-block:: console

   gst-launch-1.0 udpsrc port=5004 \
     caps='application/x-rtp,media=(string)video,encoding-name=(string)RAW,clock-rate=(int)90000,payload=(int)96,sampling=(string)YCbCr-4:2:2,depth=(string)8,width=(string)320,height=(string)240,colorimetry=(string)BT601-5' \
     ! rtpjitterbuffer latency=750 ! rtpvrawdepay ! videoconvert ! autovideosink

To send to another host, set ``CONFIG_HALOW_CAMERA_TRAP_RTP_ADDRESS`` to its
IPv4 address. To use another port, set ``CONFIG_HALOW_CAMERA_TRAP_RTP_PORT``
and update ``port`` in the command.

Set ``CONFIG_HALOW_CAMERA_TRAP_TEST_PATTERN=y`` to stream the OV5640's
built-in color bars through the same capture and RTP path.
