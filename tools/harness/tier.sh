#!/system/bin/sh
# usage: tier.sh <dir> "<name>:<wait> ..."  (root). run.sh for each <dir>/<name>.txt, logs how many
# files each added to DCIM/Lumen, then turns the experiment off.
. "$(dirname "$0")/lib.sh"
for item in $2; do
  f=${item%%:*}; w=${item##*:}
  before=$(ls /data/media/0/DCIM/Lumen | wc -l)
  sh $H/run.sh $1/$f.txt $w 2>&1
  after=$(ls /data/media/0/DCIM/Lumen | wc -l)
  echo "files: +$((after-before)) $(ls -t /data/media/0/DCIM/Lumen | head -$((after-before)) | tr '\n' ' ')"
done
disable_exp
am force-stop com.mcjosh.lumen
echo "BATCH DONE"
