<?php
// choose_types.php
// Part of the CLEAN slow control.
// James Nikkel, Yale University, 2006, 2010, 2011
// james.nikkel@yale.edu
//
// Sensor type selector. $_SESSION['choose_type'] is an array of sc_sensor_types.num values,
// read by every page that includes this file. It is always either every known index (the "All"
// tab) or exactly one index (a single type tab), so downstream pages that loop over it or call
// in_array()/any_in_array() on it need no changes.

if (empty($_SESSION['choose_type']))
    $_SESSION['choose_type'] = array($sens_type_array_index[0]);

if (!(empty($_POST['r_all'])))     // roll up all plot windows
    $_SESSION['s_roll_up'] = array_combine($sensor_names, make_new_ones_array(count($sensor_names)));

if (!(empty($_POST['ur_all'])))     // unroll all plot windows
    $_SESSION['s_roll_up'] = array_combine($sensor_names, make_new_zero_array(count($sensor_names)));

if (isset($_POST['choose_type_tab']))
{
    if ($_POST['choose_type_tab'] === 'all')
        $_SESSION['choose_type'] = $sens_type_array_index;
    elseif (in_array((int)$_POST['choose_type_tab'], $sens_type_array_index))
        $_SESSION['choose_type'] = array((int)$_POST['choose_type_tab']);
}

$is_all_selected = (count(array_diff($sens_type_array_index, $_SESSION['choose_type'])) == 0);
?>
<style>
.sc-type-tabs { font-size: 10pt; }
.sc-type-tabs form { display: inline; }
.sc-type-tabs .tab {
    font: inherit; font-size: 10pt; cursor: pointer;
    padding: 4px 12px; margin: 0 2px 0 0;
    border: 1px solid #888; border-bottom: none;
    border-radius: 4px 4px 0 0;
    background: #e3e3e3; color: #000;
}
.sc-type-tabs .tab.active { background: #fff; font-weight: bold; border-color: #444; }
.sc-type-tabs .tab.alarm { color: #c00; }
.sc-type-tabs .roller { font-size: 10pt; margin-left: 10px; }
</style>
<TABLE border="0" cellpadding="2" width="100%"><TR valign="center">
<TH align="center">
<span class="sc-type-tabs">
<?php
if (!(isset($need_roller)))
    $need_roller = 0;

if ($need_roller)
{
    echo ('<form action="'.$_SERVER['PHP_SELF'].'" method="post" title="Unroll all the plots listed below">');
    echo ('<button type="submit" name="ur_all" value="1" class="roller">Unroll All</button>');
    echo ('</form>');
}

echo ('<form action="'.$_SERVER['PHP_SELF'].'" method="post">');
echo ('<button type="submit" name="choose_type_tab" value="all" class="tab'.($is_all_selected ? ' active' : '').'">All</button>');
echo ('</form>');

foreach ($sens_type_array_index as $index)
{
    $has_alarm = 0;
    foreach ($sensor_names as $sensor_name)
        if (in_array($index, explode(",", $sensor_types[$sensor_name])) && $sensor_al_trip[$sensor_name])
            $has_alarm = 1;

    $active = (!$is_all_selected && in_array($index, $_SESSION['choose_type']));
    $classes = 'tab'.($active ? ' active' : '').($has_alarm ? ' alarm' : '');

    echo ('<form action="'.$_SERVER['PHP_SELF'].'" method="post">');
    echo ('<button type="submit" name="choose_type_tab" value="'.$index.'" class="'.$classes.'">'.$sens_type_array[$index].'</button>');
    echo ('</form>');
}

if ($need_roller)
{
    echo ('<form action="'.$_SERVER['PHP_SELF'].'" method="post" title="Roll up all the plots shown below">');
    echo ('<button type="submit" name="r_all" value="1" class="roller">Rollup All</button>');
    echo ('</form>');
}
?>
</span>
</TH>
</TR></TABLE>
