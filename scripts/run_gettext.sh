#!/bin/sh

#  Snapmaker_Orca gettext
#  Created by SoftFever on 27/5/23.
#

# Check for --full argument
FULL_MODE=false
for arg in "$@"
do
    if [ "$arg" = "--full" ]; then
        FULL_MODE=true
    fi
done

if $FULL_MODE; then
    # list.txt, the template and every .po file (the keywords are in the script too)
    python3 scripts/i18n_catalog.py update || exit 1
fi


echo "$0: working dir = $PWD"
for dir in ./localization/i18n/*/
do
    dir=${dir%*/}      # remove the trailing "/"
    lang=${dir##*/}    # extract the language identifier

    if [ -f "$dir/Snapmaker_Orca_${lang}.po" ]; then
        mkdir -p "resources/i18n/${lang}"
        if ! msgfmt --check-format -o "resources/i18n/${lang}/EdgeSlicer.mo" "$dir/Snapmaker_Orca_${lang}.po"; then
            echo "Error encountered with msgfmt command for language ${lang}."
            exit 1  # Exit the script with an error status
        fi
    fi
done
