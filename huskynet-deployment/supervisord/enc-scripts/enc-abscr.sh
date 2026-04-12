#!/bin/bash
# Script to fire up Encoding for Absolute Radio

echo "Getting Stream Key"

# Define the source URL

HARVEST_URL="http://www.radiofeeds.net/playlists/bauer.pls?station=kissnational-mp3"

DEST_URL="http://edge-bauerabsolute-05-gos2.sharp-stream.com/absoluteclassicrock.mp3?aw_0_1st.skey="$ASKEY""

# Fetch the content and extract the skey using grep and sed
# 1. curl: gets the file content
# 2. grep: finds the line with "skey="
# 3. sed: uses a regex to grab only the digits/characters after "skey=" until the end of the line or next &
KSKEY=$(curl -s "$HARVEST_URL" | grep -o 'skey=[^&]*' | cut -d'=' -f2)

# Verify the variable
if [ -z "$KSKEY" ]; then
    echo "Error: Could not retrieve skey."
else
    echo "Successfully retrieved skey: $KSKEY"

    # Example: Defining your final streaming URL
    KSTREAM_URL=""$DEST_URL""$KSKEY""
    echo "New Stream URL: $KSTREAM_URL"
    echo "New Stream Key: $KSKEY"
fi

echo "Starting encoder with URL: $KSTREAM_URL"
# The 'exec' command is critical here. It replaces the bash shell process 
# with the odr-audioenc process. This ensures Supervisor tracks and 
# controls the encoder directly, rather than tracking the bash script.
exec /usr/local/bin/odr-audioenc \
    --dab \
    --dabmode=m \
    -v "$KSTREAM_URL" \
    -C 200 \
    -b 64 \
    -r 48000 \
    -c 2 \
    -o tcp://localhost:11003 \
    -D -L --audio-resampler=samplerate -L --src-converter-type=1 \
    -p 58 \
    -P abscr-pad