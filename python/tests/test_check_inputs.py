import pytest

from sinopac.check_inputs import check


@pytest.mark.parametrize("rows", ["001,20010102", "001,20010229", "001,20010102\n001,20010102", ",20010102"])
def test_key_and_calendar(tmp_path, rows):
    path = tmp_path / "sample.csv"
    path.write_text("id,day\n" + rows + "\n")
    spec = {"columns": {"id": "text", "day": "YYYYMMDD"}, "key": ["id", "day"]}
    if rows == "001,20010102":
        check(path, spec)
    else:
        with pytest.raises(ValueError):
            check(path, spec)
