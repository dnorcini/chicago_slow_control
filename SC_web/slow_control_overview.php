<?php
  // slow_control_overview.php
  // Compact one-screen overview of all sensors, grouped by sensor type.
  // Layout (band order, sensor order, display labels) comes from aux/overview_layout.json.
  //
session_start();
$req_priv = "basic";               // every account has "basic", including the automatic guest login
include("db_login.php");
include("slow_control_page_setup.php");

$get_all_sensors = 0;              // only sensors with hide_sensor = 0, ordered by name
include("aux/get_sensor_info.php");

///////////////////////////////////////////////////////////////////  Layout
$layout_file = dirname(__FILE__)."/aux/overview_layout.json";
$layout = null;
if (is_readable($layout_file))
    $layout = json_decode(file_get_contents($layout_file), true);
$layout_ok = is_array($layout) && isset($layout['panels']) && is_array($layout['panels']);
if (!$layout_ok)
    $layout = array('panels' => array());

$labels = (isset($layout['labels']) && is_array($layout['labels'])) ? $layout['labels'] : array();
$stale_seconds = isset($layout['stale_seconds']) ? (int)$layout['stale_seconds'] : 600;

function ov_type_name($sensor_name)
{
    // Name of the sensor's (first) type, e.g. "Temperature"; "Other" if unknown.
    global $sensor_types, $sens_type_array;
    $t = explode(",", $sensor_types[$sensor_name]);
    $t = trim($t[0]);
    return isset($sens_type_array[$t]) ? $sens_type_array[$t] : "Other";
}

// Every sensor in the database, hidden ones included, to tell "hidden" from "doesn't exist yet".
$all_db_names = array();
$result = mysql_query("SELECT `name` FROM `sc_sensors`");
if ($result)
    while ($row = mysql_fetch_array($result, MYSQL_ASSOC))
        $all_db_names[$row['name']] = true;

// Bands from the JSON, in order. Hidden sensors are skipped. A listed name that isn't in the
// database at all (a sensor not implemented yet) is shown as a gray placeholder row.
$bands = array();          // title => array of sensor names
$listed = array();         // sensor name => true (real sensors only)
$placeholder = array();    // name => true for placeholder rows
$band_cols = array();      // title => 1 or 2, from the panel's optional "columns"
foreach ($layout['panels'] as $panel)
{
    if (!isset($panel['title']))
        continue;
    $title = (string)$panel['title'];
    if (!isset($bands[$title]))
        $bands[$title] = array();
    if (isset($panel['columns']))
        $band_cols[$title] = ((int)$panel['columns'] == 1) ? 1 : 2;
    if (isset($panel['sensors']) && is_array($panel['sensors']))
        foreach ($panel['sensors'] as $name)
        {
            $name = (string)$name;
            if (isset($listed[$name]) || isset($placeholder[$name]))
                continue;
            if (isset($sensor_descs[$name]))
            {
                $bands[$title][] = $name;
                $listed[$name] = true;
            }
            elseif (!isset($all_db_names[$name]) && $name !== "")
            {
                $bands[$title][] = $name;
                $placeholder[$name] = true;
            }
        }
}

// Only listed sensors are shown. With "show_unlisted": true in the JSON (or when the JSON is broken),
// visible, non-settable sensors missing from it are added to the band of their type (or a new one).
$show_unlisted = !$layout_ok || !empty($layout['show_unlisted']);
foreach ($sensor_names as $name)
{
    if (!$show_unlisted || isset($listed[$name]) || $sensor_settable[$name] == 1)
        continue;
    $title = ov_type_name($name);
    if (!isset($bands[$title]))
        $bands[$title] = array();
    $bands[$title][] = $name;
    $listed[$name] = true;
}

///////////////////////////////////////////////////////////////////  Latest values
$ov_values = array();
$ov_times  = array();
$t_max = 0;
foreach ($listed as $name => $dummy)
{
    $result = mysql_query("SELECT `time`, `value` FROM `sc_sens_".$name."` ORDER BY `time` DESC LIMIT 1");
    if ($result && ($row = mysql_fetch_array($result, MYSQL_ASSOC)))
    {
        $ov_times[$name]  = (int)$row['time'];
        $ov_values[$name] = (double)$row['value'];
        if ($ov_times[$name] > $t_max)
            $t_max = $ov_times[$name];
    }
}
mysql_close($connection);

///////////////////////////////////////////////////////////////////  Helpers
function ov_h($s)
{
    return htmlspecialchars($s, ENT_QUOTES);
}

function ov_age($seconds)
{
    if ($seconds >= 86400) return floor($seconds / 86400)."d";
    if ($seconds >= 3600)  return floor($seconds / 3600)."h";
    if ($seconds >= 60)    return floor($seconds / 60)."m";
    return max(0, $seconds)."s";
}

function ov_value_text($name)
{
    // Formatted value and unit for one sensor, as array(value, unit).
    global $ov_values, $sensor_units, $sensor_discrete_vals, $sensor_num_format;
    $v = $ov_values[$name];
    if (strncmp($sensor_units[$name], "discrete", 8) == 0)
    {
        $label = null;
        if (strpos($sensor_discrete_vals[$name], ";") !== false)
            $label = @get_disc_units_val($v, $sensor_discrete_vals[$name]);
        return array(($label === null) ? format_num($v) : trim($label), "");
    }
    return array(trim(format_num2($v, $sensor_num_format[$name])), $sensor_units[$name]);
}

///////////////////////////////////////////////////////////////////  Page
$now = time();
?>
<style>
#ov { font: 15px/1.25 Arial, Helvetica, sans-serif; color: #111; }
#ov .status { padding: 3px 8px; font-size: 0.8em; border-top: 1px solid #bbb; }
#ov .status .y { color: #e6c800; font-weight: bold; }
#ov .status .r { color: #c00; font-weight: bold; }
#ov .warn { padding: 3px 8px; background: #fde2e2; color: #900; }
/* Cards flow left to right, then top to bottom, in JSON order; each row's cards grow to fill the width. */
#ov .cards { display: flex; flex-wrap: wrap; align-content: stretch; gap: 6px; padding: 4px; box-sizing: border-box; }
#ov .card { flex: 1 1 auto; display: flex; flex-direction: column; border: 1px solid #9aa6b2; border-radius: 4px; overflow: hidden; }
#ov .card h2 { margin: 0; padding: 2px 8px; font-size: 0.85em; background: #dde3ea; border-bottom: 1px solid #9aa6b2; }
/* Inside a card: 1 or 2 columns, filled top to bottom, column by column. */
#ov .g { flex: 1; display: grid; grid-auto-flow: column; column-gap: 1.4em; align-content: space-evenly; padding: 1px 8px; }
#ov .c { display: flex; align-items: baseline; white-space: nowrap; border-bottom: 1px dotted #ddd; }
#ov .l { flex: 1; padding-right: 0.8em; }
#ov .v { text-align: right; font-family: "DejaVu Sans Mono", Menlo, Consolas, monospace; font-weight: bold; }
#ov .u { width: 3.3em; padding-left: 0.3em; color: #555; }
#ov .a { width: 2.6em; text-align: right; color: #999; font-size: 0.75em; }
#ov .stale .v, #ov .stale .u { color: #e6c800; }
#ov .alarm .l, #ov .alarm .v, #ov .alarm .u { color: #c00; font-weight: bold; }
#ov .ph .l, #ov .ph .v { color: #aaa; font-style: italic; font-weight: normal; }
</style>

<div id="ov">
<div class="status">
Last db update: <?php echo ($t_max > 0) ? date("M d, Y @ G:i:s", $t_max) : "none"; ?>.
Values in <span class="y">yellow</span> are older than <?php echo ov_h(ov_age($stale_seconds)); ?>;
<span class="r">red</span> = alarm tripped. Gray number = time since last update. Hover a row for the raw sensor name.
</div>
<?php
if (!$layout_ok)
    echo '<div class="warn">aux/overview_layout.json is missing or not valid JSON; showing default bands by sensor type.</div>';

echo '<div class="cards" id="ov_cards">';
foreach ($bands as $title => $names)
{
    $n = count($names);
    if ($n == 0)
        continue;

    // Two columns for more than 6 sensors unless the panel sets "columns"; rows per column follow from that.
    $cols = isset($band_cols[$title]) ? $band_cols[$title] : (($n > 6) ? 2 : 1);
    $rows = (int)ceil($n / $cols);

    echo '<div class="card"><h2>'.ov_h($title).'</h2>';
    echo '<div class="g" style="grid-template-rows:repeat('.$rows.',auto)">';
    foreach ($names as $name)
    {
        if (isset($placeholder[$name]))
        {
            $label = isset($labels[$name]) ? $labels[$name] : $name;
            echo '<div class="c ph" title="'.ov_h($name).': not in the database yet">';
            echo '<span class="l">'.ov_h($label).'</span>';
            echo '<span class="v">not implemented</span><span class="u"></span><span class="a"></span>';
            echo '</div>';
            continue;
        }

        $label = isset($labels[$name]) ? $labels[$name] : $sensor_descs[$name];
        $classes = array();
        if (isset($ov_times[$name]))
        {
            list($val, $unit) = ov_value_text($name);
            $age_s = $now - $ov_times[$name];
            $age = ov_age($age_s);
            if ($age_s > $stale_seconds)
                $classes[] = "stale";
        }
        else
        {
            $val = "no data";
            $unit = "";
            $age = "";
            $classes[] = "stale";
        }
        if ($sensor_al_trip[$name])
            $classes[] = "alarm";

        echo '<div class="c '.implode(" ", $classes).'" title="'.ov_h($name).'">';
        echo '<span class="l">'.ov_h($label).'</span>';
        echo '<span class="v">'.ov_h($val).'</span>';
        echo '<span class="u">'.ov_h($unit).'</span>';
        echo '<span class="a">'.ov_h($age).'</span>';
        echo '</div>';
    }
    echo '</div></div>';
}
echo '</div>';
?>
</div>

<script>
(function () {
    var box = document.getElementById("ov"), cards = document.getElementById("ov_cards");
    var touch = window.matchMedia && window.matchMedia("(pointer: coarse)").matches;
    // Stretch the cards down to the bottom of the window, so the page fills the screen.
    function stretch() {
        cards.style.minHeight = "0";
        var top = cards.getBoundingClientRect().top + window.pageYOffset;
        cards.style.minHeight = Math.max(0, window.innerHeight - top) + "px";
    }
    // Touch screens (iPad) only: shrink the font (15px down to 9px) until everything fits the window.
    // Not on desktops, so browser zoom (Cmd/Ctrl +/-) changes the text size; the cards reflow and
    // the page scrolls if it no longer fits.
    function fit() {
        if (touch) {
            var f = 15;
            box.style.fontSize = f + "px";
            cards.style.minHeight = "0";
            while (f > 9 && document.documentElement.scrollHeight > window.innerHeight) {
                f -= 0.5;
                box.style.fontSize = f + "px";
            }
        }
        stretch();
    }
    fit();
    var timer;
    window.addEventListener("resize", function () { clearTimeout(timer); timer = setTimeout(fit, 150); });
})();
</script>
</body>
</HTML>
