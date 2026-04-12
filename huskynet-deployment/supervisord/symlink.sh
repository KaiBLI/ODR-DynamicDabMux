#!/bin/bash

#!/bin/bash

# Define the source and target directories
SOURCE_DIR="/home/sysadmin/supervisor/mux/krhk-dab1"
TARGET_DIR="/etc/supervisor/conf.d"

# Verify the source directory exists before proceeding
if [ ! -d "$SOURCE_DIR" ]; then
    echo "Error: Source directory $SOURCE_DIR does not exist."
    exit 1
fi

# Loop through all items in the source directory
for filepath in "$SOURCE_DIR"/*; do
    
    # Ensure the current item is a regular file
    if [ -f "$filepath" ]; then
        
        # Extract just the filename from the path (e.g., bbcr1.conf)
        filename=$(basename "$filepath")
        
        # Create the symbolic link
        # -s creates a symbolic link
        # -f forces the link creation, overwriting any existing link with the same name
        ln -sf "$filepath" "$TARGET_DIR/$filename"
        
        echo "Linked: $filename -> $TARGET_DIR/$filename"
    fi
done

echo "Symbolic link creation complete."