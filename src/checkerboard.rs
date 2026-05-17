use eframe::egui;

const LIGHT_CELL: egui::Color32 = egui::Color32::from_gray(242);
const DARK_CELL: egui::Color32 = egui::Color32::from_gray(194);

pub fn paint_checkerboard(
    painter: &egui::Painter,
    image_rect: egui::Rect,
    clip_rect: egui::Rect,
    cell_size: f32,
) {
    let visible_rect = image_rect.intersect(clip_rect);
    if !visible_rect.is_positive() || cell_size <= 0.0 {
        return;
    }

    painter.rect_filled(visible_rect, 0.0, LIGHT_CELL);

    let start_column = ((visible_rect.min.x - image_rect.min.x) / cell_size).floor() as i32;
    let end_column = ((visible_rect.max.x - image_rect.min.x) / cell_size).ceil() as i32;
    let start_row = ((visible_rect.min.y - image_rect.min.y) / cell_size).floor() as i32;
    let end_row = ((visible_rect.max.y - image_rect.min.y) / cell_size).ceil() as i32;

    for row in start_row..end_row {
        for column in start_column..end_column {
            if (row + column) % 2 == 0 {
                continue;
            }

            let min =
                image_rect.min + egui::vec2(column as f32 * cell_size, row as f32 * cell_size);
            let max = min + egui::vec2(cell_size, cell_size);
            let cell_rect = egui::Rect::from_min_max(min, max).intersect(visible_rect);
            painter.rect_filled(cell_rect, 0.0, DARK_CELL);
        }
    }
}
